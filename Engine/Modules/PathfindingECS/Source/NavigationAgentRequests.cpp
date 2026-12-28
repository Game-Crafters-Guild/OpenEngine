#include "NavigationAgentRequests.h"

#include "Components/Navigation/NavigationAgent.h"
#include "PathfindingECS/Components/NavigationAgentState.h"
#include "Components/Navigation/NavigationSurface.h"
#include "PathfindingECS/Navigation.h"
#include "PathfindingECS/NavigationService.h"
#include "PathfindingECS/NavigationSurfaceRuntime.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "Systems/Navigation/NavigationAgentReservations.h"
#include "Systems/Navigation/NavigationStepPosition.h"

#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "Logger/Logger.h"
#include "Pathfinding/INavigationMap.h"
#include "Pathfinding/NavigationWorld.h"
#include "Pathfinding/PathBuffer.h"
#include "Types/FormatNumber.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cmath>
#include <string>

namespace GameEngine::PathfindingECS
{
namespace
{
using Components::NavigationAgent;
using Components::NavigationAgentState;
using Components::NavigationSurface;
using Navigation::StatusReason;

// How far from walkable ground a destination may lie and still be moved onto it: up or down, and
// across in radii of the agent.
constexpr float32 kDestinationHeightTolerance = 5.0f;
constexpr float32 kDestinationRadiiAcross = 2.0f;
// How far the log line of a refused destination looks for the nearest walkable ground.
constexpr float32 kNearestGroundSearch = 100.0f;

bool IsBaked(const NavigationSurface& surface)
{
    return surface.BakePhase == Components::NavigationBakePhase::Baked;
}

// An order solves on a surface whose map holds a completed bake. A rebake, a bake that waits for
// terrain and a bake that failed keep those tiles serving, so agents walk them meanwhile.
bool ServesABake(const NavigationSurface& surface, Pathfinding::NavMapHandle map)
{
    return map.IsValid() && surface.MapHoldsBake;
}

// True while the map can hold tiles from BakedData that differ from the scene: a bake has not compared them yet, or it
// has, and the rebake of the stale ones is not done. Ground that such a map lacks can still come.
bool SavedTilesCanChange(const NavigationSurface& surface)
{
    if (surface.Mode != Components::NavigationSurfaceMode::Mesh || surface.BakedData.IsNull())
        return false;
    // A stale tile whose rebake failed stays stale and is not dirty: nothing more comes for it.
    return surface.BakePhase == Components::NavigationBakePhase::Waiting ||
           surface.BakePhase == Components::NavigationBakePhase::Baking ||
           (surface.StaleTiles > 0 && surface.TilesDirty + surface.TilesBaking > 0);
}

// The mesh tiles a surface has left to bake, or to rebake once it is baked. A grid bakes as one job, so
// it has none to count.
uint32 PendingTilesOf(const NavigationSurface& surface)
{
    if (surface.Mode != Components::NavigationSurfaceMode::Mesh)
        return 0;
    if (IsBaked(surface))
        return surface.TilesDirty + surface.TilesBaking;
    return surface.BakeTotal > surface.BakeDone ? surface.BakeTotal - surface.BakeDone : 0;
}

std::string FormatPoint(const Mathematics::WorldPosition& point)
{
    return "(" + FormatFixed(point.X, 1) + ", " + FormatFixed(point.Y, 1) + ", " + FormatFixed(point.Z, 1) + ")";
}

void LogReason(ECS::EntityHandle agent, NavigationAgentState& state, const std::string& text)
{
    state.LoggedReason = state.Reason;
    Logger::Log::Warning("[PathfindingECS] Navigation agent on entity {}: {}", agent.ToString(), text);
}

std::string ReasonText(StatusReason reason, const NavigationAgentState& state)
{
    switch (reason)
    {
    case StatusReason::NoSurface:
        return "it has no navigation surface to walk: set its Surface to an entity with a NavigationSurface, or keep "
               "exactly one NavigationSurface in the scene";
    case StatusReason::SurfaceNotBaked:
        return "its request waits for its navigation surface to finish baking";
    case StatusReason::DestinationOffSurface:
        return "its destination " + FormatPoint(state.Destination) +
               " is too far from the walkable ground of its navigation surface";
    case StatusReason::StartOffSurface:
        return "it stands too far from the walkable ground of its navigation surface: move it onto the surface";
    case StatusReason::NoRoute:
        return "no walkable route reaches " + FormatPoint(state.Destination);
    case StatusReason::DynamicBody:
        return "an agent steers its Transform; a dynamic body would fight it: make the body kinematic or remove it";
    // GetStatus reads BlockedByAgent from WaitFor: no request holds it, so it is never logged.
    case StatusReason::BlockedByAgent:
    case StatusReason::None:
        break;
    }
    return {};
}

// Holds the agent's request back, Pending, until `reason` clears. The request keeps its destination
// and is solved once BindNavigationAgents no longer finds a reason.
void HoldBack(ECS::EntityHandle agent, NavigationAgentState& state, StatusReason reason, uint32 pendingTiles)
{
    ReleasePath(state);
    state.Status = Pathfinding::PathStatus::Pending;
    state.PathDirty = true;
    state.ReplanRequested = false;
    state.PathRequestSequence = 0;
    state.PendingTiles = pendingTiles;
    ReportRequestReason(agent, state, reason);
}

float32 HorizontalDistance(const Mathematics::WorldPosition& a, const Mathematics::WorldPosition& b)
{
    const Mathematics::Vector3 offset = a - b;
    return std::sqrt(offset.x * offset.x + offset.z * offset.z);
}

// True when walkable ground lies within `reach` across of the point. A grid answers a closest-point
// query with its nearest cell to any point, however far, so the distance is checked too.
bool NearGround(const Pathfinding::INavigationMap& map, const Mathematics::WorldPosition& point, float32 reach)
{
    Mathematics::WorldPosition ground;
    return map.GetClosestNavigablePoint(point, reach, ground) && HorizontalDistance(ground, point) <= reach;
}

// Moves the destination SetDestination asked for onto the walkable ground under or beside it. False when there is none.
bool MoveDestinationOntoGround(NavigationAgentState& state, float32 agentRadius, const Pathfinding::INavigationMap& map)
{
    const float32 across = kDestinationRadiiAcross * agentRadius;
    Mathematics::WorldPosition ground;
    const bool near = map.GetClosestNavigablePoint(state.Destination, std::max(kDestinationHeightTolerance, across),
                                                   ground) &&
                      HorizontalDistance(ground, state.Destination) <= across &&
                      std::abs(ground.Y - state.Destination.Y) <= kDestinationHeightTolerance;
    if (near && !map.IsPointNavigable(state.Destination, 0.0f))
        state.Destination = ground;
    return near;
}

// Refuses the request with DestinationOffSurface and the distance to the nearest ground.
void RefuseDestination(ECS::EntityHandle agent, NavigationAgentState& state, float32 agentRadius,
                       const Pathfinding::INavigationMap& map)
{
    ReleasePath(state);
    state.HasDestination = false;
    state.PathDirty = false;
    state.ReplanRequested = false;
    state.PathRequestSequence = 0;
    state.Status = Pathfinding::PathStatus::Failed;
    state.Reason = StatusReason::DestinationOffSurface;
    if (state.LoggedReason == state.Reason)
        return;

    std::string text = "its destination " + FormatPoint(state.Destination) + " is ";
    Mathematics::WorldPosition ground;
    if (map.GetClosestNavigablePoint(state.Destination, kNearestGroundSearch, ground))
    {
        const Mathematics::Vector3 offset = ground - state.Destination;
        text += FormatMeters(offset.Length(), 1) + " from the nearest walkable ground";
    }
    else
    {
        text += "more than " + FormatMeters(kNearestGroundSearch, 1) + " from walkable ground";
    }
    text += "; a destination is moved onto the ground only within " +
            FormatMeters(kDestinationHeightTolerance, 1) + " above or below it and " +
            FormatMeters(kDestinationRadiiAcross * agentRadius, 1) + " across";
    LogReason(agent, state, text);
}

// The entity of the scene's only NavigationSurface, or an invalid handle when it has none or several.
ECS::EntityHandle FindOnlyNavigationSurface(ECS::World& world)
{
    ECS::EntityHandle only{};
    uint32 count = 0;
    world.Query<ECS::Read<NavigationSurface>>().Each([&](ECS::EntityHandle entity, const NavigationSurface&) {
        only = entity;
        ++count;
    });
    return count == 1 ? only : ECS::EntityHandle{};
}

// The surface entity an agent names (or the only surface) and the map that surface owns this update
// (invalid until the surface first bakes), or NoSurface when the entity has no surface.
struct AgentSurface
{
    ECS::EntityHandle Entity;
    const NavigationSurface* Surface = nullptr;
    Pathfinding::NavMapHandle Map;
    StatusReason Reason = StatusReason::None;
};

// Resolves each surface entity the agents name once per update. It remembers the first
// kSurfacesResolvedOnce entities (a scene has one surface or a few); an agent on any further one
// resolves its own.
class SurfaceResolver
{
public:
    explicit SurfaceResolver(ECS::World& world) : m_World(world) {}

    AgentSurface Resolve(ECS::EntityHandle entity)
    {
        for (std::size_t i = 0; i < m_Count; ++i)
            if (m_Known[i].Entity == entity)
                return m_Known[i];
        AgentSurface surface;
        surface.Entity = entity;
        surface.Surface =
            entity.IsValid() && m_World.IsValid(entity) ? m_World.GetComponent<NavigationSurface>(entity) : nullptr;
        if (surface.Surface)
            surface.Map = ResolveNavigationSurfaceMap(m_World, *surface.Surface);
        else
            surface.Reason = StatusReason::NoSurface;
        if (m_Count < m_Known.size())
            m_Known[m_Count++] = surface;
        return surface;
    }

private:
    static constexpr std::size_t kSurfacesResolvedOnce = 8;
    ECS::World& m_World;
    std::array<AgentSurface, kSurfacesResolvedOnce> m_Known{};
    std::size_t m_Count = 0;
};

// Ends the agent's make-way, walk back or turn back: it has no home, and stands where it is.
void EndMakeWay(NavigationAgentState& state)
{
    state.MakeWayFor = 0;
    state.MakeWayVia = 0;
    state.MakeWayCell = 0;
    state.MakeWayLeg = 0;
    state.MakeWayUntil = 0.0f;
    state.MakeWayStage = Components::NavigationMakeWayStage::ToViaCell;
    state.MakeWayHome = 0;
    state.MakeWayHomeYaw = 0.0f;
    state.MakeWayPlace = {};
    state.MakeWayDepth = 0;
}

void BindAgent(ECS::EntityHandle entity, const NavigationAgent& agent, NavigationAgentState& state,
               const AgentSurface& resolved, bool dynamicBody)
{
    const Pathfinding::NavMapHandle map = dynamicBody ? Pathfinding::NavMapHandle{} : resolved.Map;
    // Cells on another map than the agent's go at once, also when a game wrote the map handle itself.
    if (map.Index != state.CellMapIndex || map.Generation != state.CellMapGeneration)
        ClearNavigationAgentReservations(state);
    // A make-way names cells or places of the agent's map: on another map it ends where the agent stands.
    if (map.Index != state.NavMapIndex || map.Generation != state.NavMapGeneration)
    {
        EndMakeWay(state);
        state.AskedAtVersion = 0;
    }
    state.NavMapIndex = map.Index;
    state.NavMapGeneration = map.Generation;
    if (!state.HasDestination)
        return;

    if (dynamicBody)
        return HoldBack(entity, state, StatusReason::DynamicBody, 0);
    if (resolved.Reason == StatusReason::NoSurface)
        return HoldBack(entity, state, StatusReason::NoSurface, 0);
    if (!ServesABake(*resolved.Surface, resolved.Map))
        return HoldBack(entity, state, StatusReason::SurfaceNotBaked, PendingTilesOf(*resolved.Surface));

    const NavigationSurface& surface = *resolved.Surface;
    const bool groundCanCome = SavedTilesCanChange(surface);
    // The map gives the same answer until a tile changes it, so orders that wait through a long load ask it nothing.
    if (groundCanCome && state.AskedAtVersion == surface.BakeVersion && state.Reason == StatusReason::SurfaceNotBaked)
        return HoldBack(entity, state, StatusReason::SurfaceNotBaked, PendingTilesOf(surface));
    if (state.PathDirty || state.ReplanRequested)
        state.AskedAtVersion = groundCanCome ? surface.BakeVersion : 0;

    // The agent's own radius; the surface's, the one its mesh is built for, when the agent has none.
    const float32 agentRadius = agent.Radius > 0.0f ? agent.Radius : surface.AgentRadius;
    const Pathfinding::INavigationMap* uncheckedOn =
        state.DestinationUnchecked ? NavigationService::Get().GetMap(resolved.Map) : nullptr;
    const bool refused = uncheckedOn && !MoveDestinationOntoGround(state, agentRadius, *uncheckedOn);
    if (refused && groundCanCome)
        return HoldBack(entity, state, StatusReason::SurfaceNotBaked, PendingTilesOf(surface));

    // Whatever held the order back has cleared: it joins the solve queue.
    state.PendingTiles = 0;
    if (HoldsRequestBack(state.Reason))
        state.Reason = StatusReason::None;
    if (uncheckedOn)
        state.DestinationUnchecked = false;
    if (refused)
        RefuseDestination(entity, state, agentRadius, *uncheckedOn);
}

void ResetRequest(NavigationAgentState& state)
{
    ReleasePath(state);
    state.HasDestination = false;
    state.PathDirty = false;
    state.ReplanRequested = false;
    state.PathRequestSequence = 0;
    state.BlockedBy = 0;
    state.LastBlockedBy = 0;
    EndMakeWay(state);
    state.BlockedRetryTime = 0.0f;
    state.DestinationHolder = 0;
    state.DestinationWaitUntil = 0.0f;
    state.WaitFor = 0;
    state.DestinationUnchecked = false;
    state.AskedAtVersion = 0;
    state.Status = Pathfinding::PathStatus::Invalid;
    state.Reason = StatusReason::None;
    state.LoggedReason = StatusReason::None;
    state.PendingTiles = 0;
    state.Velocity = {};
}
} // namespace

void BindNavigationAgents(ECS::World& world)
{
    const ECS::EntityHandle onlySurface = FindOnlyNavigationSurface(world);
    SurfaceResolver surfaces(world);
    const auto surfaceOf = [&](const NavigationAgent& agent) {
        return surfaces.Resolve(agent.Surface.IsValid() ? agent.Surface : onlySurface);
    };

    // The query's archetype tells whether an agent has a physics body, so no agent is looked up.
    world.Query<ECS::Read<NavigationAgent>, ECS::Write<NavigationAgentState>, ECS::Read<Components::PhysicsBody>>()
        .Each([&](ECS::EntityHandle entity, const NavigationAgent& agent, NavigationAgentState& state,
                  const Components::PhysicsBody& body) {
            BindAgent(entity, agent, state, surfaceOf(agent), body.motionType == Physics::MotionType::Dynamic);
        });
    auto withoutBody = world.Query<ECS::Read<NavigationAgent>, ECS::Write<NavigationAgentState>>();
    withoutBody.Without<Components::PhysicsBody>();
    withoutBody.Each([&](ECS::EntityHandle entity, const NavigationAgent& agent, NavigationAgentState& state) {
        BindAgent(entity, agent, state, surfaceOf(agent), false);
    });
}

bool HoldsRequestBack(StatusReason reason)
{
    return reason == StatusReason::NoSurface || reason == StatusReason::SurfaceNotBaked ||
           reason == StatusReason::DynamicBody;
}

Pathfinding::PathRequest BuildPathRequest(ECS::EntityHandle entity, const NavigationAgent& agent,
                                          const Mathematics::WorldPosition& start,
                                          const Mathematics::WorldPosition& end, float32 currentTime)
{
    Pathfinding::PathRequest request;
    request.Start = start;
    request.End = end;
    request.AgentRadius = agent.Radius;
    request.AgentHeight = agent.Height;
    request.ExcludeAgentId = NavigationAgentId(entity);
    request.CurrentTime = currentTime;
    request.SmoothPath = agent.SmoothPaths;
    return request;
}

StatusReason ClassifyFailedSolve(const Pathfinding::INavigationMap& map, const Pathfinding::PathRequest& request)
{
    // The reach across within which a solve itself finds the walkable ground under its two ends.
    const float32 reach = 4.0f * request.AgentRadius;
    if (!NearGround(map, request.Start, reach))
        return StatusReason::StartOffSurface;
    if (!NearGround(map, request.End, reach))
        return StatusReason::DestinationOffSurface;
    return StatusReason::NoRoute;
}

void ReleasePath(NavigationAgentState& state)
{
    const Pathfinding::PathHandle path{state.PathIndex, state.PathGeneration};
    auto* navWorld = NavigationService::TryGet();
    if (!navWorld || !path.IsValid())
        return;
    navWorld->GetPathBuffer().FreePath(path);
    state.PathIndex = 0;
    state.PathGeneration = 0;
}

void ReportRequestReason(ECS::EntityHandle agent, NavigationAgentState& state, StatusReason reason)
{
    state.Reason = reason;
    if (reason == StatusReason::None)
    {
        state.LoggedReason = StatusReason::None;
        return;
    }
    if (state.LoggedReason != reason)
        LogReason(agent, state, ReasonText(reason, state));
}

} // namespace GameEngine::PathfindingECS

namespace GameEngine::Navigation
{

bool SetDestination(ECS::World& world, ECS::EntityHandle agent, Mathematics::WorldPosition worldPoint)
{
    auto* state = world.HasComponent<Components::NavigationAgent>(agent)
                      ? world.GetComponentForWrite<Components::NavigationAgentState>(agent)
                      : nullptr;
    if (!state)
        return false;
    PathfindingECS::ResetRequest(*state);
    state->Destination = worldPoint;
    state->HasDestination = true;
    state->PathDirty = true;
    state->DestinationUnchecked = true;
    state->Status = Pathfinding::PathStatus::Pending;
    ++state->Order;
    return true;
}

void ClearDestination(ECS::World& world, ECS::EntityHandle agent)
{
    if (!world.HasComponent<Components::NavigationAgent>(agent))
        return;
    if (auto* state = world.GetComponentForWrite<Components::NavigationAgentState>(agent))
        PathfindingECS::ResetRequest(*state);
}

AgentStatus GetStatus(ECS::World& world, ECS::EntityHandle agent)
{
    return ReadAgentStatus(world, agent);
}

Pathfinding::NavMapHandle MakeAgentPathRequest(ECS::World& world, ECS::EntityHandle agent,
                                               Mathematics::WorldPosition destination,
                                               Pathfinding::PathRequest& outRequest)
{
    const auto* config = world.HasComponent<Components::NavigationAgent>(agent)
                             ? world.GetComponent<Components::NavigationAgent>(agent)
                             : nullptr;
    const auto* state = config ? world.GetComponent<Components::NavigationAgentState>(agent) : nullptr;
    if (!state)
        return {};
    const auto* placed = world.GetComponent<Components::WorldTransform>(agent);
    const Mathematics::WorldPosition start =
        placed ? PathfindingECS::FindStepPosition(world, agent, *state, world.GetComponent<Components::Transform>(agent),
                                                  *placed)
               : state->StepPosition;
    // Time 0 reads every stamp on the map as live. The movement pass sweeps the stamps that expire at its
    // end, so a solve sees the stamps that a solve at the navigation clock sees.
    outRequest = PathfindingECS::BuildPathRequest(agent, *config, start, destination, 0.0f);

    PathfindingECS::SurfaceResolver surfaces(world);
    const PathfindingECS::AgentSurface surface =
        surfaces.Resolve(config->Surface.IsValid() ? config->Surface : PathfindingECS::FindOnlyNavigationSurface(world));
    if (!surface.Surface || !PathfindingECS::ServesABake(*surface.Surface, surface.Map))
        return {};
    return surface.Map;
}

AgentStatus ReadAgentStatus(const ECS::World& world, ECS::EntityHandle agent)
{
    const auto* state = world.HasComponent<Components::NavigationAgent>(agent)
                            ? world.GetComponent<Components::NavigationAgentState>(agent)
                            : nullptr;
    if (!state)
        return {};
    AgentStatus status;
    status.Reason = state->Reason;
    status.PendingTiles = state->PendingTiles;
    status.PartialPath = state->Status == Pathfinding::PathStatus::Partial;
    switch (state->Status)
    {
    case Pathfinding::PathStatus::Invalid: status.State = AgentState::Idle; break;
    case Pathfinding::PathStatus::Pending: status.State = AgentState::Waiting; break;
    case Pathfinding::PathStatus::Complete:
    case Pathfinding::PathStatus::Partial:
        status.State = state->HasDestination ? AgentState::Walking : AgentState::Arrived;
        break;
    case Pathfinding::PathStatus::Failed: status.State = AgentState::Failed; break;
    }
    // A walker whose way a body closes for good waits for it (NavigationAgentState::WaitFor).
    if (status.State == AgentState::Walking && state->WaitFor != 0)
    {
        status.State = AgentState::Waiting;
        status.Reason = StatusReason::BlockedByAgent;
    }
    return status;
}

} // namespace GameEngine::Navigation
