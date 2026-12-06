#include "PathfindingECS/Systems/NavigationMovementSystem.h"
#include "NavigationAgentRequests.h"
#include "PathfindingECS/NavigationService.h"
#include "PathfindingECS/NavigationSurfaceRuntime.h"
#include "Components/Navigation/NavigationAgent.h"
#include "PathfindingECS/Components/NavigationAgentState.h"
#include "Components/Navigation/NavigationSurface.h"
#include "Systems/Navigation/NavigationMakeWay.h"
#include "Systems/Navigation/NavigationStepPosition.h"
#include "PathfindingECS/Systems/NavigationWorldHooks.h"
#include "Components/Transform.h"
#include "ECS/Query.h"
#include "Mathematics/Geometry.h"
#include "Pathfinding/NavigationWorld.h"
#include "Pathfinding/PathBuffer.h"
#include "Pathfinding/GridMap.h"
#include "Pathfinding/DetourNavMap.h"
#include "Pathfinding/ObstacleAvoidance.h"
#include "Pathfinding/PathfindingTypes.h"

#include <cmath>
#include <algorithm>

namespace GameEngine::PathfindingECS
{

namespace
{

constexpr float32 kReservationLookaheadSeconds = 1.5f;
// Square meters. An offset of 1e-6 m or less steers as it is.
constexpr float32 kMinSteerOffsetSquared = 1e-12f;

void AdvanceWaypoints(Components::NavigationAgentState& state, const Pathfinding::PathBuffer& pathBuffer)
{
    Pathfinding::PathHandle pathHandle{state.PathIndex, state.PathGeneration};
    uint32 pointCount = pathBuffer.GetPointCount(pathHandle);

    state.CurrentPathPointIndex++;

    if (state.CurrentPathPointIndex >= pointCount)
    {
        // Arrived: the path's Status (Complete, or Partial for a path that
        // ends short of the destination) stays, so GetStatus reports Arrived.
        state.HasDestination = false;
        state.Velocity = {};
        return;
    }

    state.CurrentWaypoint = pathBuffer.GetPoint(pathHandle, state.CurrentPathPointIndex);
    const uint32 nextIdx = state.CurrentPathPointIndex + 1;
    state.NextWaypoint = nextIdx < pointCount ? pathBuffer.GetPoint(pathHandle, nextIdx) : state.CurrentWaypoint;
}

void ReserveFootprint(Pathfinding::GridMap& gridMap, uint32 cellX, uint32 cellZ,
                      uint32 agentId, float32 currentTime, float32 expirationTime, float32 agentRadius,
                      Pathfinding::CellStamp stamp)
{
    const int32 r = static_cast<int32>(gridMap.FootprintRadiusInCells(agentRadius));
    for (int32 rdz = -r; rdz <= r; ++rdz)
    {
        for (int32 rdx = -r; rdx <= r; ++rdx)
        {
            const int32 rx = static_cast<int32>(cellX) + rdx;
            const int32 rz = static_cast<int32>(cellZ) + rdz;
            if (rx < 0 || rz < 0)
                continue;
            gridMap.ReserveCell(static_cast<uint32>(rx), static_cast<uint32>(rz), agentId, stamp, currentTime,
                                expirationTime);
        }
    }
}

void ReserveCellsAlongPath(const Components::NavigationAgent& agent,
                           Components::NavigationAgentState& state,
                           Pathfinding::NavigationWorld& navWorld,
                           const Mathematics::WorldPosition& position,
                           float32 currentTime)
{
    Pathfinding::NavMapHandle mapHandle{state.NavMapIndex, state.NavMapGeneration};
    auto* gridMap = navWorld.GetGridMap(mapHandle);
    if (!gridMap)
        return;

    // Drop the previous stamp first so cells the agent has left are not
    // taxed for the remaining reservation TTL.
    if (agent.AgentId != 0)
        gridMap->ClearReservationsForAgent(agent.AgentId);
    state.CellReservationOwner = 0;

    Pathfinding::PathHandle pathHandle{state.PathIndex, state.PathGeneration};
    auto& pathBuffer = navWorld.GetPathBuffer();
    uint32 pointCount = pathBuffer.GetPointCount(pathHandle);

    float32 lookaheadDist = agent.Speed * kReservationLookaheadSeconds;
    float32 accumulatedDist = 0.0f;
    Mathematics::WorldPosition previous = position;

    float32 expirationTime = currentTime + kReservationLookaheadSeconds;

    uint32 hereX = 0;
    uint32 hereZ = 0;
    const Mathematics::Vector3 here = gridMap->GetSettings().ToLocal(position);
    if (gridMap->LocalToCell(here, hereX, hereZ))
        ReserveFootprint(*gridMap, hereX, hereZ, agent.AgentId, currentTime, expirationTime, agent.Radius,
                         Pathfinding::CellStamp::MovingBody);

    for (uint32 i = state.CurrentPathPointIndex; i < pointCount && accumulatedDist < lookaheadDist; ++i)
    {
        const Mathematics::WorldPosition point = pathBuffer.GetPoint(pathHandle, i);
        const Mathematics::Vector3 step = point - previous;
        accumulatedDist += Mathematics::Vector3{step.x, 0.0f, step.z}.Length();
        previous = point;

        uint32 cellX = 0;
        uint32 cellZ = 0;
        const Mathematics::Vector3 cell = gridMap->GetSettings().ToLocal(point);
        if (gridMap->LocalToCell(cell, cellX, cellZ))
            ReserveFootprint(*gridMap, cellX, cellZ, agent.AgentId, currentTime, expirationTime, agent.Radius,
                             Pathfinding::CellStamp::Lookahead);
    }

    if (agent.AgentId != 0)
        state.CellReservationOwner = agent.AgentId;
}

void ReserveStandingCell(const Components::NavigationAgent& agent,
                         Components::NavigationAgentState& state,
                         Pathfinding::NavigationWorld& /*navWorld*/,
                         const Mathematics::WorldPosition& position,
                         float32 currentTime)
{
    StampNavigationAgentOccupancy(agent, state, position, currentTime);
}

// Seconds of game time a crowd agent stands held off its goal before it counts as arrived.
constexpr float32 kCrowdStallArrivalSeconds = 0.25f;
// Agents one crowd steers. Each mesh surface has its own crowd.
constexpr uint32 kMaxCrowdAgents = 128;

// The crowd that holds the agent's crowd agent, or null when the agent holds none, that crowd's map
// is gone or the crowd is shut down or started again. A stale handle names a slot that another agent
// may now hold.
Pathfinding::CrowdManager* HeldCrowd(Pathfinding::NavigationWorld& navWorld,
                                     const Components::NavigationAgentState& state)
{
    if (state.CrowdAgentHandle < 0)
        return nullptr;
    Pathfinding::CrowdManager* crowd = navWorld.GetCrowd(state.CrowdMap);
    return crowd && crowd->GetGeneration() == state.CrowdGeneration ? crowd : nullptr;
}

// True when the agent's last path reached its destination, or the reachable point nearest it.
bool ReachedPathEnd(const Components::NavigationAgentState& state)
{
    return state.Status == Pathfinding::PathStatus::Complete || state.Status == Pathfinding::PathStatus::Partial;
}

// The end of a crowd agent's path: the destination, or the reachable point nearest it on a Partial
// path. Before the path is solved the end is the destination.
Mathematics::WorldPosition CrowdGoal(const Components::NavigationAgentState& state, const Pathfinding::PathBuffer& pathBuffer)
{
    const Pathfinding::PathHandle path{state.PathIndex, state.PathGeneration};
    const uint32 pointCount = pathBuffer.GetPointCount(path);
    if (pointCount > 0)
        return pathBuffer.GetPoint(path, pointCount - 1);
    return state.Destination;
}

// A crowd agent has arrived once it stands within its stopping distance, across, of its goal; or
// once the crowd has held it off its goal for kCrowdStallArrivalSeconds (a group ordered to one
// point forms a pile there). Vertically it may be off by up to its height.
bool ReachedCrowdGoal(const Components::NavigationAgent& agent, const Components::NavigationAgentState& state,
                      const Pathfinding::PathBuffer& pathBuffer, const Pathfinding::CrowdManager& crowd,
                      const Mathematics::WorldPosition& position)
{
    const Mathematics::Vector3 toGoal = CrowdGoal(state, pathBuffer) - position;
    const float32 dx = toGoal.x;
    const float32 dz = toGoal.z;
    if (std::abs(toGoal.y) > agent.Height)
        return false;
    if (dx * dx + dz * dz <= agent.StoppingDistance * agent.StoppingDistance)
        return true;
    return crowd.GetAgentHeldOffSeconds(state.CrowdAgentHandle) >= kCrowdStallArrivalSeconds;
}

// The crowd parameters of the agent's configuration. The query ranges stay 0: the crowd derives
// them from the radius.
Pathfinding::CrowdAgentParams CrowdParamsOf(const Components::NavigationAgent& agent)
{
    Pathfinding::CrowdAgentParams params;
    params.Radius = agent.Radius;
    params.Height = agent.Height;
    params.MaxSpeed = agent.Speed;
    params.MaxAcceleration = agent.Acceleration;
    params.AvoidanceQuality = static_cast<Pathfinding::ObstacleAvoidanceQuality>(agent.AvoidanceQuality);
    params.SeparationWeight = agent.SeparationWeight;
    return params;
}

// True when the crowd agent steers with the configuration's values. The derived query ranges are
// not compared.
bool SteersWith(const Pathfinding::CrowdAgentParams& held, const Pathfinding::CrowdAgentParams& wanted)
{
    return held.Radius == wanted.Radius && held.Height == wanted.Height && held.MaxSpeed == wanted.MaxSpeed &&
           held.MaxAcceleration == wanted.MaxAcceleration && held.AvoidanceQuality == wanted.AvoidanceQuality &&
           held.SeparationWeight == wanted.SeparationWeight;
}

// Removes the agent's crowd agent from the crowd that holds it; the last agent to leave shuts that
// crowd down.
void LeaveCrowd(Pathfinding::NavigationWorld& navWorld, Components::NavigationAgentState& state)
{
    navWorld.RemoveCrowdAgent(state.CrowdMap, state.CrowdGeneration, state.CrowdAgentHandle);
    state.CrowdAgentHandle = -1;
}

// Adds the agent at `position` to the crowd of its map. A walking agent starts the crowd unless a
// new-layout bake holds its order back; an arrived agent joins a started crowd only, marked arrived.
// Without a crowd to join, the state stays as it is.
void JoinCrowd(Pathfinding::NavigationWorld& navWorld, const Components::NavigationAgent& agent,
               Components::NavigationAgentState& state, const Mathematics::WorldPosition& position, bool arrived)
{
    const Pathfinding::NavMapHandle map{state.NavMapIndex, state.NavMapGeneration};
    Pathfinding::CrowdManager* crowd = nullptr;
    if (arrived)
        crowd = navWorld.GetCrowd(map);
    else if (!HoldsRequestBack(state.Reason))
        crowd = navWorld.StartCrowd(map, kMaxCrowdAgents);
    if (!crowd)
        return;
    state.CrowdAgentHandle = crowd->AddAgent(position, CrowdParamsOf(agent));
    state.CrowdMap = map;
    state.CrowdGeneration = crowd->GetGeneration();
    if (state.CrowdAgentHandle < 0)
        return;
    crowd->SetAgentTarget(state.CrowdAgentHandle, state.Destination);
    state.CrowdOrder = state.Order;
    if (arrived)
        crowd->MarkAgentArrived(state.CrowdAgentHandle);
}

// Keeps the agent's crowd agent in `crowd` in step with the agent's configuration and its order.
// An arrived agent stays in the crowd as a stationary member, so a group's pile keeps its place;
// ClearDestination, a refused order or a failed one removes it.
void SteerCrowdAgent(Pathfinding::NavigationWorld& navWorld, const Components::NavigationAgent& agent,
                     Components::NavigationAgentState& state, Pathfinding::CrowdManager& crowd)
{
    if (!state.HasDestination && !ReachedPathEnd(state))
        return LeaveCrowd(navWorld, state);

    // The configuration is the source of truth: a change of it reaches the crowd agent here. The
    // crowd update of the step ran first, so the crowd steers with it from the next step.
    const Pathfinding::CrowdAgentParams params = CrowdParamsOf(agent);
    if (!SteersWith(crowd.GetAgentParams(state.CrowdAgentHandle), params))
        crowd.SetAgentParams(state.CrowdAgentHandle, params);

    // A new order: the crowd agent takes its destination. The order number, not PathDirty, tells:
    // the path solve clears PathDirty earlier in the step.
    if (state.HasDestination && !state.DestinationUnchecked && state.CrowdOrder != state.Order)
    {
        crowd.SetAgentTarget(state.CrowdAgentHandle, state.Destination);
        state.CrowdOrder = state.Order;
    }
}

// Puts a mesh agent at `position` into the crowd of its own map: an agent on another map than its
// crowd agent's, or whose map is gone, leaves that crowd first. The crowd steers toward the
// destination once BindNavigationAgents has checked it (moved it onto the ground, or refused it).
void UpdateCrowdMembership(Pathfinding::NavigationWorld& navWorld, const Components::NavigationAgent& agent,
                           Components::NavigationAgentState& state, const Mathematics::WorldPosition& position)
{
    const Pathfinding::NavMapHandle map{state.NavMapIndex, state.NavMapGeneration};
    if (state.CrowdAgentHandle >= 0 && state.CrowdMap != map)
        LeaveCrowd(navWorld, state);
    if (Pathfinding::CrowdManager* crowd = HeldCrowd(navWorld, state))
        return SteerCrowdAgent(navWorld, agent, state, *crowd);

    // A crowd shut down or started again holds none of the old agents: a walking agent joins again and
    // steers, an arrived one joins again at its place. PathDirty stays set: it is the request that
    // NavigationPathfindingSystem serves, also one the solve budget deferred.
    const bool steers = state.HasDestination && !state.DestinationUnchecked;
    const bool rejoinsArrived = state.CrowdAgentHandle >= 0 && !state.HasDestination && ReachedPathEnd(state);
    if (steers || rejoinsArrived)
        JoinCrowd(navWorld, agent, state, position, rejoinsArrived);
    else
        state.CrowdAgentHandle = -1;
}

// A peer may already overlap the agent when a spawn, teleport or another
// movement owner publishes its position. Only occupancy newly entered by this
// update is an obstruction: rejecting the existing footprint would repeatedly
// replan to the same start-cell centre without ever letting the agent leave.
// This value is local to one update; it grants no permission to reenter later.
struct StartingFootprint
{
    uint32 X = 0;
    uint32 Z = 0;
    uint32 Radius = 0;
    bool Valid = false;

    bool Contains(uint32 x, uint32 z) const
    {
        return Valid && std::abs(static_cast<int64>(x) - X) <= Radius &&
               std::abs(static_cast<int64>(z) - Z) <= Radius;
    }
};

bool NewCellOccupiedByOther(const Pathfinding::GridMap& grid, uint32 x, uint32 z,
                            const StartingFootprint& start, uint32 agentId, float32 currentTime)
{
    return !start.Contains(x, z) && grid.IsOccupiedByOther(x, z, agentId, currentTime);
}

bool NewPositionOccupiedByOther(const Pathfinding::GridMap& grid, const Mathematics::Vector3& local,
                                const StartingFootprint& start, uint32 agentId, float32 currentTime)
{
    uint32 cx = 0;
    uint32 cz = 0;
    if (!grid.LocalToCell(local, cx, cz))
        return false;
    return NewCellOccupiedByOther(grid, cx, cz, start, agentId, currentTime);
}

// The segment clears every blocked cell outside `openCells` by `radius`. A
// zero radius has no swept test to exempt cells from, so it takes Raycast's
// line and forgives a first hit inside `openCells`.
bool SegmentClearOfWalls(const Pathfinding::GridMap& grid, const Mathematics::Vector3& start,
                         const Mathematics::Vector3& end, float32 radius,
                         const Pathfinding::GridMap::CellRange* openCells)
{
    if (radius > 0.0f)
        return grid.IsSegmentClear(start, end, radius, openCells);

    const Pathfinding::GridSettings& settings = grid.GetSettings();
    Mathematics::WorldPosition hit;
    if (!grid.Raycast(settings.ToWorld(start), settings.ToWorld(end), hit))
        return true;
    uint32 hitCx = 0, hitCz = 0;
    const Mathematics::Vector3 hitPoint = settings.ToLocal(hit);
    return openCells && grid.LocalToCell(hitPoint, hitCx, hitCz) &&
           openCells->Contains(static_cast<int32>(hitCx), static_cast<int32>(hitCz));
}

} // anonymous namespace

// Moves each agent's StepPosition and turns its StepYaw (NavigationAgentState) by one simulation
// step. The Transform and WorldTransform are read only to take an agent's place or facing when it is
// new or something else moved or turned it; NavigationPoseBlendSystem draws the agent.
void NavigationMovementSystem::Update(ECS::World& world, float32 deltaTime)
{
    auto* navWorld = NavigationService::TryGet();
    if (!navWorld)
        return;

    m_AccumulatedTime += deltaTime;
    auto& pathBuffer = navWorld->GetPathBuffer();

    // Step the crowds first so position/velocity reads below
    // reflect the latest state. Running this after reads would introduce
    // a 1-step lag where agents appear stationary on their first step.
    navWorld->UpdateCrowds(deltaTime);

    // Dynamic-obstacle application lives in NavigationSurfaceSystem: dynamic-blocked
    // is an unsynchronized GridMap field that path solves read, so its writes
    // sit behind that system's HasActivePathJobs gate. This system only reads
    // map content (Raycast / IsCellBlocked) and writes reservations, after the
    // pathfinding system's solves have finished.

    // Each mesh agent steers in the crowd of its own map.
    world.Query<ECS::Read<Components::NavigationAgent>,
                ECS::Write<Components::NavigationAgentState>,
                ECS::Optional<Components::Transform>,
                ECS::Read<Components::WorldTransform>>().Each(
        [&](ECS::EntityHandle entity, const Components::NavigationAgent& agent,
            Components::NavigationAgentState& state,
            const Components::Transform* transform,
            const Components::WorldTransform& wt)
        {
            const Mathematics::WorldPosition& step = TakeStepPosition(world, entity, state, transform, wt);
            UpdateCrowdMembership(*navWorld, agent, state, step);
        });

    // Move agents along their paths
    world.Query<ECS::Read<Components::NavigationAgent>,
                ECS::Write<Components::NavigationAgentState>,
                ECS::Optional<Components::Transform>,
                ECS::Read<Components::WorldTransform>>().Each(
        [&](ECS::EntityHandle entity, const Components::NavigationAgent& agent,
            Components::NavigationAgentState& state,
            const Components::Transform* transform,
            const Components::WorldTransform& wt)
        {
            TakeStepPosition(world, entity, state, transform, wt);
            Pathfinding::CrowdManager* crowd = HeldCrowd(*navWorld, state);
            // The step starts where the last one ended; an agent that does not move holds both.
            state.PreviousStepPosition = state.StepPosition;
            const Mathematics::WorldPosition agentPosition = state.StepPosition;
            // Halt / arrival: drop the lookahead corridor but keep a body
            // stamp on the cell the agent is standing in so others cannot
            // walk through idle units.
            if (!state.HasDestination)
            {
                // An arrived crowd agent keeps its place and yields to a push: the crowd moves it. An agent that
                // the crowd did not move keeps its exact place.
                if (crowd && crowd->IsAgentActive(state.CrowdAgentHandle))
                {
                    if (!crowd->HoldsAgentAt(state.CrowdAgentHandle, state.StepPosition))
                        state.StepPosition = crowd->GetAgentPosition(state.CrowdAgentHandle);
                    return;
                }
                ReserveStandingCell(agent, state, *navWorld, agentPosition, m_AccumulatedTime);
                return;
            }

            // Detour crowd-based movement: when the agent has a valid crowd handle,
            // read position and velocity from the crowd simulation instead of steering manually.
            if (crowd)
            {
                if (crowd->IsAgentActive(state.CrowdAgentHandle))
                {
                    const Mathematics::WorldPosition crowdPosition = crowd->GetAgentPosition(state.CrowdAgentHandle);
                    if (!crowd->HoldsAgentAt(state.CrowdAgentHandle, state.StepPosition))
                        state.StepPosition = crowdPosition;

                    state.Velocity = crowd->GetAgentVelocity(state.CrowdAgentHandle);
                    if (ReachedCrowdGoal(agent, state, pathBuffer, *crowd, crowdPosition))
                    {
                        // Arrived: the crowd agent stays in the crowd, stationary.
                        crowd->MarkAgentArrived(state.CrowdAgentHandle);
                        state.HasDestination = false;
                        state.Velocity = {};
                    }
                    return; // crowd handles movement
                }
            }

            if (state.MakeWayFor != 0)
            {
                m_Contended = true;
                StepAside(agent, state, *navWorld, deltaTime, m_AccumulatedTime);
                return;
            }

            // A hold (WaitFor, set by ResolveRefusals): the agent walks back to its cell's center and stands there as
            // a refused step, so the pass decides again in this step. It reads no other body.
            if (state.WaitFor != 0)
            {
                uint32 cellX = 0;
                uint32 cellZ = 0;
                auto* grid = navWorld->GetGridMap({state.NavMapIndex, state.NavMapGeneration});
                if (grid && grid->LocalToCell(grid->GetSettings().ToLocal(agentPosition), cellX, cellZ))
                {
                    StepToOwnCellCenter(agent, state, grid->GetSettings().ToWorld(grid->CellCenter(cellX, cellZ)),
                                        deltaTime);
                    state.Velocity = {};
                    state.BlockedBy = state.WaitFor;
                    m_Contended = true;
                    ReserveStandingCell(agent, state, *navWorld, state.StepPosition, m_AccumulatedTime);
                    return;
                }
                state.WaitFor = 0;
            }

            const Pathfinding::PathStatus status = state.Status;
            if (status != Pathfinding::PathStatus::Complete &&
                status != Pathfinding::PathStatus::Partial)
            {
                // No path to follow (queued for a solve, Failed): the agent
                // stands, so it reports no velocity.
                state.Velocity = {};
                if (status == Pathfinding::PathStatus::Failed)
                    ReserveStandingCell(agent, state, *navWorld, agentPosition, m_AccumulatedTime);
                return;
            }

            // Proximity check: verify the upcoming path is still walkable.
            // If any cell on the way to the next few waypoints is now blocked
            // (obstacle placed, etc.), trigger immediate re-pathing instead of
            // waiting for the replan timer.
            //
            // Sweeps the agent's body from its position along consecutive
            // waypoints (GridMap::IsSegmentClear, the test the path smoother
            // keeps shortcuts to), so a body pushed off its route that would
            // clip a blocked cell re-paths, and the cells between endpoints of
            // a smoothed straight segment are covered. A hex grid sweeps the
            // line, as Raycast does: IsSegmentClear models a hex cell as a
            // rectangle, and its rows are only sqrt(3)/4 of a cell from a cell
            // centre, so a body wider than that re-paths a valid route every
            // step and never moves. For large agents, also checks the full
            // footprint at each waypoint, the cell clearance A* solves with.
            Pathfinding::NavMapHandle proxyMapHandle{state.NavMapIndex, state.NavMapGeneration};
            auto* proxyGridMap = navWorld->GetGridMap(proxyMapHandle);
            StartingFootprint startFootprint;
            // The agent's offset from the grid's origin, which the grid's cell tests read.
            Mathematics::Vector3 gridPosition;
            if (proxyGridMap)
            {
                gridPosition = proxyGridMap->GetSettings().ToLocal(agentPosition);
                startFootprint.Valid = proxyGridMap->LocalToCell(gridPosition, startFootprint.X, startFootprint.Z);
                startFootprint.Radius = proxyGridMap->FootprintRadiusInCells(agent.Radius);
            }
            if (proxyGridMap && !state.PathDirty)
            {
                Pathfinding::PathHandle proxyPath{state.PathIndex, state.PathGeneration};
                uint32 proxyPointCount = pathBuffer.GetPointCount(proxyPath);
                constexpr uint32 kLookaheadPoints = 5;
                uint32 checkEnd = std::min(state.CurrentPathPointIndex + kLookaheadPoints, proxyPointCount);

                uint32 destCx = 0;
                uint32 destCz = 0;
                const Mathematics::Vector3 destination = proxyGridMap->GetSettings().ToLocal(state.Destination);
                const bool destOk = proxyGridMap->LocalToCell(destination, destCx, destCz);

                // The ring around an open dest cell counts as open: the dest's obstacle stamp and
                // the ground off the grid next to it. A blocked cell beyond the ring is a real wall.
                Pathfinding::GridMap::CellRange destRing;
                const bool destRingOpen = destOk && !proxyGridMap->IsCellBlocked(destCx, destCz);
                if (destRingOpen)
                {
                    destRing.MinX = static_cast<int32>(destCx) - 1;
                    destRing.MinZ = static_cast<int32>(destCz) - 1;
                    destRing.MaxX = static_cast<int32>(destCx) + 1;
                    destRing.MaxZ = static_cast<int32>(destCz) + 1;
                }
                const float32 sweepRadius =
                    proxyGridMap->GetSettings().Type == Pathfinding::GridType::Square ? agent.Radius : 0.0f;

                Mathematics::Vector3 rayStart = gridPosition;
                for (uint32 pi = state.CurrentPathPointIndex; pi < checkEnd && !state.PathDirty; ++pi)
                {
                    const Mathematics::Vector3 waypoint =
                        proxyGridMap->GetSettings().ToLocal(pathBuffer.GetPoint(proxyPath, pi));

                    if (!SegmentClearOfWalls(*proxyGridMap, rayStart, waypoint, sweepRadius,
                                             destRingOpen ? &destRing : nullptr))
                    {
                        state.PathDirty = true;
                        break;
                    }
                    rayStart = waypoint;

                    uint32 cellX = 0, cellZ = 0;
                    if (!proxyGridMap->LocalToCell(waypoint, cellX, cellZ))
                        continue;
                    // A body in the dest cell is a stand-off, not a wall (PathDirty there livelocks a dest-allowed
                    // close): the agent stops short of a standing body and waits for a moving one. A body on the
                    // route solves again at once, then at most once a retry period; ResolveRefusals picks who yields.
                    const bool destCell = destOk && cellX == destCx && cellZ == destCz;
                    if (!destCell &&
                        NewCellOccupiedByOther(*proxyGridMap, cellX, cellZ, startFootprint,
                                               agent.AgentId, m_AccumulatedTime))
                    {
                        if (TakeBlockedRetry(state, m_AccumulatedTime))
                            state.PathDirty = true;
                        continue;
                    }
                    if (startFootprint.Radius == 0)
                        continue;

                    const int32 r = static_cast<int32>(startFootprint.Radius);
                    for (int32 dz = -r; dz <= r && !state.PathDirty; ++dz)
                    {
                        for (int32 dx = -r; dx <= r && !state.PathDirty; ++dx)
                        {
                            const int32 fx = static_cast<int32>(cellX) + dx;
                            const int32 fz = static_cast<int32>(cellZ) + dz;
                            if (fx < 0 || fz < 0)
                                continue;
                            const bool destFoot =
                                destOk &&
                                static_cast<uint32>(fx) == destCx &&
                                static_cast<uint32>(fz) == destCz;
                            if (proxyGridMap->IsCellBlocked(static_cast<uint32>(fx), static_cast<uint32>(fz)))
                                state.PathDirty = true;
                            else if (!destFoot &&
                                     NewCellOccupiedByOther(*proxyGridMap, static_cast<uint32>(fx),
                                                            static_cast<uint32>(fz), startFootprint,
                                                            agent.AgentId, m_AccumulatedTime) &&
                                     TakeBlockedRetry(state, m_AccumulatedTime))
                                state.PathDirty = true;
                        }
                    }
                }
            }

            // The agent steers by the offset to its waypoint and steps in double, so a step is the same
            // wherever the agent stands.
            Mathematics::Vector3 direction = state.CurrentWaypoint - agentPosition;
            float32 distSq = direction.LengthSquared();
            const float32 stoppingDistSq = agent.StoppingDistance * agent.StoppingDistance;

            // Check if we have reached the current waypoint (squared distance avoids sqrt)
            if (distSq < stoppingDistSq)
            {
                AdvanceWaypoints(state, pathBuffer);
                if (!state.HasDestination)
                {
                    ReserveStandingCell(agent, state, *navWorld, agentPosition, m_AccumulatedTime);
                    return;
                }

                direction = state.CurrentWaypoint - agentPosition;
                distSq = direction.LengthSquared();
            }

            if (distSq > kMinSteerOffsetSquared)
            {
                direction = direction.Normalize();
            }

            const float32 t = std::min(1.0f, agent.Acceleration * deltaTime);
            state.Velocity = Mathematics::Lerp(state.Velocity, direction * agent.Speed, t);

            const Mathematics::WorldPosition next = agentPosition + state.Velocity * deltaTime;
            const Mathematics::Vector3 gridNext =
                proxyGridMap ? proxyGridMap->GetSettings().ToLocal(next) : Mathematics::Vector3();

            if (proxyGridMap &&
                NewPositionOccupiedByOther(*proxyGridMap, gridNext, startFootprint, agent.AgentId,
                                           m_AccumulatedTime))
            {
                uint32 destCx = 0;
                uint32 destCz = 0;
                uint32 nextCx = 0;
                uint32 nextCz = 0;
                const Mathematics::Vector3 destination = proxyGridMap->GetSettings().ToLocal(state.Destination);
                const bool destCell =
                    proxyGridMap->LocalToCell(destination, destCx, destCz) &&
                    proxyGridMap->LocalToCell(gridNext, nextCx, nextCz) &&
                    destCx == nextCx && destCz == nextCz;
                // A body with a destination in the destination cell can leave it: the agent waits for it as
                // for a body on its route, for a bounded time. A standing body, a stamp that is not a body,
                // or a holder that has not left within the bound stops it short.
                const Pathfinding::CellReservation& destHolder = proxyGridMap->GetCellReservation(nextCx, nextCz);
                const bool destHolderPasses = destCell && destHolder.IsActive(m_AccumulatedTime) &&
                                              destHolder.AgentId != agent.AgentId && destHolder.Occupancy != 0 &&
                                              destHolder.Standing == 0 &&
                                              WaitForDestinationHolder(state, destHolder.AgentId, m_AccumulatedTime);
                if (destCell && !destHolderPasses)
                {
                    state.HasDestination = false;
                    state.Velocity = {};
                    ReserveStandingCell(agent, state, *navWorld, agentPosition, m_AccumulatedTime);
                    return;
                }
                // The agent keeps its path and stands; ResolveRefusals decides at the end of the step whether
                // it waits, makes way or solves again.
                proxyGridMap->LocalToCell(gridNext, nextCx, nextCz);
                state.BlockedBy = proxyGridMap->GetCellReservation(nextCx, nextCz).AgentId;
                m_Contended = true;
                state.Velocity = {};
                ReserveStandingCell(agent, state, *navWorld, agentPosition, m_AccumulatedTime);
                return;
            }

            state.StepPosition = next;

            // Reserve cells along path for grid-based agents
            Pathfinding::NavMapHandle mapHandle{state.NavMapIndex, state.NavMapGeneration};
            if (navWorld->GetGridMap(mapHandle))
            {
                if (state.PathDirty)
                {
                    ReserveStandingCell(agent, state, *navWorld, next, m_AccumulatedTime);
                }
                else
                {
                    ReserveCellsAlongPath(agent, state, *navWorld, next, m_AccumulatedTime);
                }
            }
        });

    if (m_Contended)
    {
        ResolveRefusals(world, *navWorld, deltaTime, m_AccumulatedTime);
        m_Contended = false;
    }

    // Each agent turns toward the velocity this step gave it, from its own facing or from the
    // facing that something else gave it (TakeStepYaw).
    world.Query<ECS::Read<Components::NavigationAgent>,
                ECS::Write<Components::NavigationAgentState>,
                ECS::Optional<Components::Transform>,
                ECS::Read<Components::WorldTransform>>().Each(
        [&](ECS::EntityHandle entity, const Components::NavigationAgent& agent,
            Components::NavigationAgentState& state,
            const Components::Transform* transform,
            const Components::WorldTransform& wt)
        {
            TakeStepYaw(world, entity, state, transform, wt);
            TurnTowardVelocity(agent, state, deltaTime);
        });

    // Clear expired reservations on all grid maps using the current accumulated time
    world.Query<ECS::Read<Components::NavigationSurface>>().Each(
        [&](ECS::EntityHandle /*e*/, const Components::NavigationSurface& source)
        {
            auto* gridMap = ResolveNavigationSurfaceGrid(world, source);
            if (gridMap)
            {
                gridMap->ClearExpiredReservations(m_AccumulatedTime);
            }
        });

}

} // namespace GameEngine::PathfindingECS
