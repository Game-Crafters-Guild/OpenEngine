#pragma once
#include "Mathematics/Vector2.h"
#include "Mathematics/WorldPosition.h"
#include "Pathfinding/PathfindingTypes.h"
#include "PathfindingECS/NavigationScriptApi.h"
#include "Types/Types.h"
#include <type_traits>

namespace GameEngine::Components
{

// How far a make-way has come (NavigationAgentState::MakeWayStage). On a grid, the agent that makes way walks to
// the center of its own cell, then to its aside cell; the agent it makes way for then stands in the via cell. On a
// mesh, an agent with no order walks in the crowd to its place aside (ToAsideCell), then back (ToHome, AtHome).
enum class NavigationMakeWayStage : uint8
{
    // To the center of its own cell, which is the via cell, then one straight leg to the aside cell.
    ToViaCell,
    ToAsideCell,
    PasserInViaCell,
    // A back-out: to the center of its own cell, then cell by cell on the legs that ResolveRefusals sets.
    ToWalkStart,
    // An agent with no order whose make-way ended (MakeWayFor 0): cell by cell back to MakeWayHome, or on a mesh
    // to MakeWayPlace.
    ToHome,
    // That agent stands on its home cell's center, or on a mesh at MakeWayPlace, and turns to MakeWayHomeYaw; then
    // it has no home.
    AtHome,
};

// Runtime state for navigation agents (written every simulation step by movement/pathfinding systems).
// Separated from NavigationAgent config for cache efficiency - systems that only
// read config (e.g., debug display) don't pollute cache lines with hot runtime data.
struct NavigationAgentState
{
    // Destination
    Mathematics::WorldPosition Destination;
    bool HasDestination = false;
    bool PathDirty = true;
    // Set by NavigationPathfindingSystem's replan timer: a refresh of a path
    // that is still valid, so the agent keeps walking it until the new solve
    // lands. PathDirty (orders, the corridor checks) drops the path instead.
    bool ReplanRequested = false;
    // The agent id (navigation gives each agent its entity's slot index plus 1) under which this
    // agent holds stamped cells (body or lookahead) on the map that CellMapIndex names; 0 while it holds none.
    uint32 CellReservationOwner = 0;
    // The map that holds those cells. A clear reads it, so a write to NavMapIndex does not leave them behind.
    uint32 CellMapIndex = 0;
    uint32 CellMapGeneration = 0;

    // Path reference (PathHandle packed)
    uint32 PathIndex = 0;
    uint32 PathGeneration = 0;
    uint32 CurrentPathPointIndex = 0;

    // Cached waypoints (written by pathfinding, read by movement)
    Mathematics::WorldPosition CurrentWaypoint;
    Mathematics::WorldPosition NextWaypoint;

    // Velocity from steering, in meters per second.
    Mathematics::Vector3 Velocity;

    // The agent's place after the step before the last one (runtime, not saved).
    // NavigationPoseBlendSystem draws the agent between it and StepPosition by the clock's alpha.
    Mathematics::WorldPosition PreviousStepPosition{};
    /// The agent's place after the last simulation step (runtime, not saved). A simulation system reads
    /// this field, not the Transform, which holds the pose drawn between the last two steps. It holds
    /// a value only while HasStepPosition is set.
    Mathematics::WorldPosition StepPosition{};
    // The position that navigation last drew the agent at. Another position in the Transform of an
    // agent with no Parent, or in the WorldTransform of any other agent, means that something else
    // moved it: the next step starts from that place, with no blend.
    Mathematics::WorldPosition DrawnPosition{};
    // False until a simulation step took the agent's place from its WorldTransform.
    bool HasStepPosition = false;

    // The agent's facing after the last step and the step before it, in radians about +Y (runtime,
    // not saved). Yaw 0 faces +Z; a positive yaw turns +Z toward +X. NavigationPoseBlendSystem draws
    // the facing between the two by the clock's alpha.
    float32 StepYaw = 0.0f;
    float32 PreviousStepYaw = 0.0f;
    // The yaw that navigation last drew the agent at, and the X (in `x`) and Z (in `y`) of the +Z
    // column of the basis it wrote. Another X or Z in that column means that something else turned
    // the agent: the next step starts from that facing.
    float32 DrawnYaw = 0.0f;
    Mathematics::Vector2 DrawnFacing{};

    // The order as Navigation::GetStatus reports it. Status is the path's: Invalid with no order,
    // Pending while the order waits, Complete or Partial while the agent walks and after it arrives
    // (HasDestination false), Failed. Reason says why a Failed or Pending order does not move the
    // agent; PendingTiles counts the surface tiles that an order with SurfaceNotBaked waits for.
    Pathfinding::PathStatus Status = Pathfinding::PathStatus::Invalid;
    Navigation::StatusReason Reason = Navigation::StatusReason::None;
    uint32 PendingTiles = 0;
    // The last Reason logged for this order (runtime, not saved): each reason is logged once when
    // the order reaches it, not on every retry. None after a path is found or a new order.
    Navigation::StatusReason LoggedReason = Navigation::StatusReason::None;
    // Set by Navigation::SetDestination: the destination is moved onto the surface's walkable ground,
    // or refused, once the surface has baked tiles (runtime, not saved).
    bool DestinationUnchecked = false;
    // The surface's BakeVersion that the order last asked for ground and a path, or 0 when no tile from BakedData could
    // change any more (runtime, not saved). An order that finds no ground at its destination, or comes to the end of a
    // Partial path, waits with SurfaceNotBaked until a tile changes the version or none can change.
    uint64 AskedAtVersion = 0;

    // The map of the surface the agent's Surface resolves to, written by NavigationPathfindingSystem
    // each update (runtime, not saved); invalid while the agent has no surface or has a dynamic body.
    uint32 NavMapIndex = 0;
    uint32 NavMapGeneration = 0;

    // Detour crowd handle (-1 = not in crowd), the map whose crowd holds it and that crowd's generation
    // (runtime, not saved). A handle whose map is gone or whose crowd started again counts as no
    // handle: each start of a crowd has its own generation.
    int32 CrowdAgentHandle = -1;
    Pathfinding::NavMapHandle CrowdMap;
    uint32 CrowdGeneration = 0;
    // Counts the orders Navigation::SetDestination gave (runtime, not saved). The crowd agent steers
    // to the goal of order CrowdOrder, and takes the goal of the current order when the two differ.
    uint32 Order = 0;
    uint32 CrowdOrder = 0;
    // The point that the crowd agent steers to and arrives at (runtime, not saved): the last point of a
    // Partial path, else the destination.
    Mathematics::WorldPosition CrowdGoal;

    // Replan timer (runtime, not saved)
    float32 ReplanTimer = 0.0f;

    // The agent's place in NavigationPathfindingSystem's solve queue (runtime,
    // not saved): set the first Update a request (HasDestination with PathDirty
    // or ReplanRequested) is seen, kept while it waits, 0 when the agent is
    // not queued.
    uint32 PathRequestSequence = 0;

    // Runtime state of agents that refuse each other's cells, not saved. ResolveRefusals sets it by the rules
    // in NavigationMakeWay.cpp.
    // The fields below that name an agent hold its agent id; 0 is none.
    // The agent whose body refused this agent's step in this step; ResolveRefusals clears it.
    uint32 BlockedBy = 0;
    // BlockedBy of the last step in which ResolveRefusals ran: a refusal by the same body is not a first refusal.
    uint32 LastBlockedBy = 0;
    // The agent this one makes way for. It walks to the center of the cell it stood in, then on to MakeWayCell,
    // and holds there until that agent has gone through MakeWayVia, the last cell of its walk on that agent's
    // route, or until MakeWayUntil.
    uint32 MakeWayFor = 0;
    uint32 MakeWayVia = 0;
    uint32 MakeWayCell = 0;
    // The cell whose center the agent that makes way walks to now.
    uint32 MakeWayLeg = 0;
    float32 MakeWayUntil = 0.0f;
    NavigationMakeWayStage MakeWayStage = NavigationMakeWayStage::ToViaCell;
    // An agent with no order that makes way has a home: the cell it stood in (MakeWayHome) and its facing there
    // (MakeWayHomeYaw, radians), to which it walks back and turns (stages ToHome, AtHome). MakeWayDepth is 1 when
    // an agent with an order moved it, 2 when an agent that walks back moved it, and 0 with no home.
    uint32 MakeWayHome = 0;
    float32 MakeWayHomeYaw = 0.0f;
    // On a mesh surface, the place that an agent with no order stood in before its make-way: its home.
    Mathematics::WorldPosition MakeWayPlace{};
    uint8 MakeWayDepth = 0;
    // A blocked agent solves its path again no earlier than this time (TakeBlockedRetry). On a mesh, a crowd agent that
    // stands, and an agent with no order in its way, decide no earlier than this time (ResolveMeshMakeWay).
    float32 BlockedRetryTime = 0.0f;
    // The body with a destination that holds this agent's destination cell; a new order clears it.
    uint32 DestinationHolder = 0;
    // The agent waits for DestinationHolder to leave until this time, then stops one cell short. A holder that
    // makes way is waited for until its make-way ends and one retry period more.
    float32 DestinationWaitUntil = 0.0f;
    // The body that closes this agent's way and does not make way; GetStatus reads Waiting with BlockedByAgent. On a
    // grid ResolveRefusals writes it each pass (a stamp of no agent gives none); on a mesh ResolveMeshMakeWay writes
    // it, and a step in which the agent comes nearer its goal clears it.
    uint32 WaitFor = 0;
};

static_assert(std::is_trivially_copyable_v<NavigationAgentState>);
static_assert(std::is_standard_layout_v<NavigationAgentState>);

/// Makes `state` the state of a copy of its agent in the same world. The order stays, with its number, which the task
/// of an AI agent waits for. The path, the stamped cells and the place in the crowd belong to the original: the copy
/// forgets them without a release, asks for a path of its own and joins the crowd where it stands.
inline void ClearNavigationAgentRuntimeState(NavigationAgentState& state)
{
    NavigationAgentState copied;
    copied.Destination = state.Destination;
    copied.HasDestination = state.HasDestination;
    copied.Order = state.Order;
    copied.PathDirty = state.HasDestination;
    copied.DestinationUnchecked = state.HasDestination;
    // An order that waits or walks starts again. One that ended keeps its result.
    copied.Status = state.HasDestination ? Pathfinding::PathStatus::Pending : state.Status;
    copied.Reason = state.HasDestination ? Navigation::StatusReason::None : state.Reason;
    state = copied;
}

} // namespace GameEngine::Components
