#include "Systems/Navigation/NavigationMeshMakeWay.h"

#include "Components/Navigation/NavigationAgent.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/Interpolation.h"
#include "Memory/ScratchScope.h"
#include "Pathfinding/DetourNavMap.h"
#include "Pathfinding/NavigationWorld.h"
#include "Pathfinding/ObstacleAvoidance.h"
#include "PathfindingECS/Components/NavigationAgentState.h"
#include "Systems/Navigation/NavigationAgentReservations.h"
#include "Systems/Navigation/NavigationCrowdMembership.h"
#include "Systems/Navigation/NavigationMakeWayRule.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <memory_resource>
#include <span>
#include <tuple>
#include <vector>

namespace GameEngine::PathfindingECS
{

using namespace MakeWay;
using Components::NavigationMakeWayStage;

namespace
{

// The corners a crowd agent steers by (Detour's DT_CROWDAGENT_MAX_CORNERS).
constexpr std::size_t kRouteCorners = 4;
// Meters: an agent this near its place has walked back to it.
constexpr float32 kHomeReachedMeters = 0.01f;
// The points along a walker's route, one stander's radius apart, at which the stander looks for a place aside: a walk of
// at most 16 m along the route at the default radius.
constexpr int32 kAsidePoints = 32;
// An agent with no order farther than this many of the walker's radii does not hold the walker: the crowd's collision
// query range, which CrowdManager derives as 12 radii.
constexpr float32 kHoldRangeRadii = 12.0f;

// One mesh agent at the end of the step, and what the pass decides for it.
struct MeshRecord
{
    uint32 Id = 0;
    Pathfinding::NavMapHandle Map;
    Pathfinding::CrowdManager* Crowd = nullptr;
    Pathfinding::CrowdAgentHandle Handle = Pathfinding::kInvalidCrowdAgent;
    bool HasOrder = false;
    bool HoldsPlace = false;
    // A crowd agent that stands (StandsInCrowd).
    bool Stands = false;
    uint32 MakeWayFor = 0;
    NavigationMakeWayStage Stage = NavigationMakeWayStage::ToViaCell;
    uint8 Depth = 0;
    float32 Until = 0.0f;
    float32 RetryTime = 0.0f;
    uint32 WaitFor = 0;
    float32 Radius = 0.0f;
    float32 Height = 0.0f;
    float32 Speed = 0.0f;
    Mathematics::WorldPosition Position;
    // The place it stood before its make-way, and the point its crowd agent steers to.
    Mathematics::WorldPosition Home;
    Mathematics::WorldPosition Goal;
    // Written by the pass: the state takes the record's values; the crowd agent takes Goal as its target, or stands.
    bool Changed = false;
    bool Retarget = false;
    bool Arrive = false;
    // A walker of this step asked this agent to make way: a later walker of the step that finds it keeps its turn.
    bool Asked = false;
};

// True when the agent walks back to its place in the crowd.
bool WalksBack(const MeshRecord& record)
{
    return !record.HasOrder && record.MakeWayFor == 0 && record.Stage == NavigationMakeWayStage::ToHome;
}

// True when an agent with no order makes way, walks back or turns back at its place: the one rule of MakesWay and
// MakesWayInCrowd.
bool MakesWay(bool hasOrder, uint32 makeWayFor, NavigationMakeWayStage stage)
{
    return !hasOrder &&
           (makeWayFor != 0 || stage == NavigationMakeWayStage::ToHome || stage == NavigationMakeWayStage::AtHome);
}

bool MakesWay(const MeshRecord& record)
{
    return MakesWay(record.HasOrder, record.MakeWayFor, record.Stage);
}

MeshRecord* FindRecord(std::span<MeshRecord> records, uint32 id)
{
    const auto found = std::lower_bound(records.begin(), records.end(), id,
                                        [](const MeshRecord& record, uint32 value) { return record.Id < value; });
    return found != records.end() && found->Id == id ? &*found : nullptr;
}

// A crowd agent's way: where it stands, then its steering corners, as offsets from where it stands.
struct Route
{
    std::array<Mathematics::Vector3, kRouteCorners + 1> Points{};
    std::size_t Count = 0;
    float32 Length = 0.0f;
};

Route RouteOf(const MeshRecord& record)
{
    Route route;
    route.Points[0] = {};
    route.Count = 1;
    if (!record.Crowd)
        return route;
    std::array<Mathematics::WorldPosition, kRouteCorners> corners;
    const uint32 cornerCount = record.Crowd->GetAgentCorners(record.Handle, corners);
    for (uint32 corner = 0; corner < cornerCount; ++corner)
    {
        route.Points[route.Count] = corners[corner] - record.Position;
        route.Length += Mathematics::GroundDistance(route.Points[route.Count - 1], route.Points[route.Count]);
        ++route.Count;
    }
    return route;
}

// The distance across from `point` to the route, and the length along the route to the route's point nearest it.
struct OnRoute
{
    float32 Across = std::numeric_limits<float32>::max();
    float32 Along = 0.0f;
};

OnRoute Locate(const Route& route, const Mathematics::Vector2& point)
{
    OnRoute nearest;
    if (route.Count == 1)
    {
        nearest.Across = point.Length();
        return nearest;
    }
    float32 start = 0.0f;
    for (std::size_t leg = 1; leg < route.Count; ++leg)
    {
        const Mathematics::Vector2 from = Mathematics::GroundPoint(route.Points[leg - 1]);
        const Mathematics::Vector2 to = Mathematics::GroundPoint(route.Points[leg]);
        const Mathematics::Vector2 onLeg = Mathematics::ClosestPointOnSegment(point, from, to);
        const float32 across = (onLeg - point).Length();
        if (across < nearest.Across)
        {
            nearest.Across = across;
            nearest.Along = start + (onLeg - from).Length();
        }
        start += (to - from).Length();
    }
    return nearest;
}

// The point `along` meters along the route, and the direction of its leg there.
Mathematics::Vector3 PointAlong(const Route& route, float32 along, Mathematics::Vector2& direction)
{
    float32 start = 0.0f;
    for (std::size_t leg = 1; leg < route.Count; ++leg)
    {
        const Mathematics::Vector3& from = route.Points[leg - 1];
        const Mathematics::Vector3& to = route.Points[leg];
        const float32 length = Mathematics::GroundDistance(from, to);
        if (length <= 0.0f)
            continue;
        if (along <= start + length || leg + 1 == route.Count)
        {
            direction = (Mathematics::GroundPoint(to) - Mathematics::GroundPoint(from)) * (1.0f / length);
            const float32 t = Math::Clamp01((along - start) / length);
            return Mathematics::Lerp(from, to, t);
        }
        start += length;
    }
    direction = {};
    return route.Points[route.Count - 1];
}

// A crowd agent that stands and decides in this step: its route, and the agent with no order nearest in its way.
struct Decider
{
    MeshRecord* Walker = nullptr;
    // The depth of the make-way it starts (DepthOfStandingMakeWay), never 0.
    uint8 Depth = 0;
    Route Way;
    // False when the walker's crowd is full (CrowdTakesAgent).
    bool CrowdHasRoom = true;
    MeshRecord* Stander = nullptr;
    float32 StanderAlong = std::numeric_limits<float32>::max();
};

// True when `record` has no order and stands in the walker's way within its hold range: the route passes within their
// two radii of it, `along` meters ahead of the walker. An agent within the two radii of the walker's goal does not
// count: the arrival rules serve a goal that an agent stands on. Nor does one outside a full crowd: it holds no place.
bool StandsInWay(const MeshRecord& record, const Decider& decider, float32& along)
{
    const MeshRecord& walker = *decider.Walker;
    if (record.Id == walker.Id || record.Map != walker.Map || record.HasOrder || MakesWay(record) ||
        (!record.Crowd && !decider.CrowdHasRoom) ||
        Mathematics::GroundDistance(record.Position, walker.Goal) < walker.Radius + record.Radius)
        return false;
    const Mathematics::Vector3 offset = record.Position - walker.Position;
    if (std::abs(offset.y) > 0.5f * (walker.Height + record.Height))
        return false;
    const Mathematics::Vector2 at = Mathematics::GroundPoint(offset);
    if (at.Length() > kHoldRangeRadii * walker.Radius)
        return false;
    const OnRoute on = Locate(decider.Way, at);
    along = on.Along;
    return on.Along > 0.0f && on.Across < walker.Radius + record.Radius;
}

// For each decider, the agent with no order nearest along its route in its way, the lowest id first on a tie: one
// pass over the records for all deciders of the step.
void FindStandersInWay(std::span<MeshRecord> records, std::span<Decider> deciders)
{
    for (MeshRecord& record : records)
    {
        for (Decider& decider : deciders)
        {
            float32 along = 0.0f;
            if (StandsInWay(record, decider, along) && along < decider.StanderAlong)
            {
                decider.Stander = &record;
                decider.StanderAlong = along;
            }
        }
    }
}

// True when another agent than `self` and `passer` stands at `place`, or makes way to it, within the two radii.
bool PlaceTaken(std::span<const MeshRecord> records, const Mathematics::WorldPosition& place, const MeshRecord& self,
                const MeshRecord& passer)
{
    for (const MeshRecord& record : records)
    {
        if (record.Id == self.Id || record.Id == passer.Id || record.Map != self.Map)
            continue;
        const float32 reach = self.Radius + record.Radius;
        if (Mathematics::GroundDistance(record.Position, place) < reach ||
            (record.MakeWayFor != 0 && Mathematics::GroundDistance(record.Goal, place) < reach))
            return true;
    }
    return false;
}

struct Aside
{
    Mathematics::WorldPosition Place;
    float32 WalkSeconds = 0.0f;
};

// A place for `stander` beside the route of `passer`, at most kAsidePoints points one stander's radius apart from the
// route point nearest it: the first walkable point, stander's side first, that a line from the route reaches, beyond
// the two radii from the route, so also from a goal on the route. The search ends at the goal. False when none.
bool FindPlaceAside(const Pathfinding::DetourNavMap& mesh, std::span<const MeshRecord> records, const MeshRecord& stander,
                    const MeshRecord& passer, const Route& route, Aside& aside)
{
    const Mathematics::Vector2 at = Mathematics::GroundPoint(stander.Position - passer.Position);
    const Mathematics::Vector2 goal = Mathematics::GroundPoint(passer.Goal - passer.Position);
    const float32 clear = passer.Radius + stander.Radius;
    const float32 offset = clear + stander.Radius;
    float32 along = Locate(route, at).Along;
    for (int32 point = 0; point < kAsidePoints && along <= route.Length; ++point, along += stander.Radius)
    {
        Mathematics::Vector2 direction;
        const Mathematics::Vector3 onRoute = PointAlong(route, along, direction);
        const Mathematics::Vector2 ground = Mathematics::GroundPoint(onRoute);
        if ((ground - goal).Length() < clear)
            return false;
        const Mathematics::WorldPosition from = passer.Position + onRoute;
        Mathematics::WorldPosition hit;
        if (mesh.Raycast(stander.Position, from, hit))
            continue;
        const Mathematics::Vector2 left{-direction.y, direction.x};
        const float32 standerSide = Mathematics::Vector2::Dot(at - ground, left) < 0.0f ? -1.0f : 1.0f;
        for (const float32 side : {standerSide, -standerSide})
        {
            const Mathematics::Vector2 beside = left * (side * offset);
            Mathematics::WorldPosition place;
            if (!mesh.GetClosestNavigablePoint(from + Mathematics::Vector3{beside.x, 0.0f, beside.y}, stander.Radius, place))
                continue;
            const Mathematics::Vector2 placed = Mathematics::GroundPoint(place - passer.Position);
            if (Locate(route, placed).Across < clear || mesh.Raycast(from, place, hit) ||
                PlaceTaken(records, place, stander, passer))
                continue;
            aside.Place = place;
            const float32 walk = (ground - at).Length() + (placed - ground).Length();
            aside.WalkSeconds = stander.Speed > 0.0f ? walk / stander.Speed : 0.0f;
            return true;
        }
    }
    return false;
}

// The crowd agents that stand and would move an agent, in turn order: the earliest retry time first, then the lowest
// id; at most kMeshDecisionsPerStep, each with its route. One that moves no agent (depth 0) decides here, with no turn.
void TakeTurns(std::span<MeshRecord> records, std::pmr::vector<Decider>& deciders, float32 currentTime)
{
    for (MeshRecord& record : records)
    {
        if (!record.Stands)
            continue;
        const uint8 depth = DepthOfStandingMakeWay(record.HasOrder, WalksBack(record), record.Depth);
        if (depth != 0)
        {
            deciders.push_back({&record, depth});
            continue;
        }
        record.RetryTime = currentTime + kBlockedRetrySeconds;
        record.Changed = true;
    }
    const auto earlier = [](const Decider& first, const Decider& second) {
        return std::tie(first.Walker->RetryTime, first.Walker->Id) < std::tie(second.Walker->RetryTime, second.Walker->Id);
    };
    const std::size_t turns = std::min(deciders.size(), static_cast<std::size_t>(kMeshDecisionsPerStep));
    std::partial_sort(deciders.begin(), deciders.begin() + static_cast<std::ptrdiff_t>(turns), deciders.end(), earlier);
    deciders.resize(turns);
    for (Decider& decider : deciders)
    {
        decider.Way = RouteOf(*decider.Walker);
        decider.CrowdHasRoom = CrowdTakesAgent(*decider.Walker->Crowd);
    }
}

// A crowd agent that stands: the agent with no order nearest in its way makes way for it, unless it holds its place
// or finds no place aside; a walker with an order then waits for it (WaitFor). One decision a retry period. When an
// earlier walker of this step asked that agent, the walker keeps its turn: the next step sees the agent's new state.
void DecideForStandingAgent(const Decider& decider, std::span<MeshRecord> records, Pathfinding::NavigationWorld& navWorld,
                            float32 currentTime)
{
    MeshRecord* stander = decider.Stander;
    if (stander && stander->Asked)
        return;
    MeshRecord& walker = *decider.Walker;
    walker.RetryTime = currentTime + kBlockedRetrySeconds;
    walker.Changed = true;
    const uint32 holder = walker.HasOrder && stander ? stander->Id : 0;
    if (!stander || !MayMakeWay(stander->HasOrder, stander->HoldsPlace, MakesWay(*stander), stander->RetryTime, currentTime))
    {
        if (!stander || stander->HoldsPlace)
            walker.WaitFor = holder;
        return;
    }
    stander->RetryTime = currentTime + kBlockedRetrySeconds;
    stander->Changed = true;
    stander->Asked = true;
    const Pathfinding::DetourNavMap* mesh = navWorld.GetDetourNavMap(stander->Map);
    Aside aside;
    if (!mesh || !FindPlaceAside(*mesh, records, *stander, walker, decider.Way, aside))
    {
        walker.WaitFor = holder;
        return;
    }
    walker.WaitFor = 0;
    stander->MakeWayFor = walker.Id;
    stander->Stage = NavigationMakeWayStage::ToAsideCell;
    stander->Depth = decider.Depth;
    stander->Home = stander->Position;
    stander->Goal = aside.Place;
    stander->Until = MakeWayUntil(aside.WalkSeconds, currentTime);
    stander->Retarget = true;
}

// True when `passer` has gone by the place of `yielder`: it stands beyond their two radii from it, and its route ahead
// passes it at the two radii or more.
bool HasGoneBy(const MeshRecord& passer, const MeshRecord& yielder)
{
    const float32 clear = passer.Radius + yielder.Radius;
    const Mathematics::Vector2 home = Mathematics::GroundPoint(yielder.Home - passer.Position);
    if (home.Length() < clear)
        return false;
    const OnRoute on = Locate(RouteOf(passer), home);
    return on.Along <= 0.0f || on.Across >= clear;
}

// Ends a make-way by the rule (MakeWayEnds): the agent then walks back to its place.
void DecideEnd(MeshRecord& yielder, std::span<MeshRecord> records, float32 currentTime)
{
    const MeshRecord* passer = FindRecord(records, yielder.MakeWayFor);
    const bool movesOn = passer && (passer->HasOrder || WalksBack(*passer));
    const bool goneBy = movesOn && currentTime < yielder.Until && HasGoneBy(*passer, yielder);
    if (!MakeWayEnds(movesOn, goneBy, yielder.Until, currentTime))
        return;
    const float32 walk = Mathematics::GroundDistance(yielder.Home, yielder.Position);
    yielder.MakeWayFor = 0;
    yielder.Stage = NavigationMakeWayStage::ToHome;
    yielder.Goal = yielder.Home;
    yielder.Until = currentTime + (yielder.Speed > 0.0f ? walk / yielder.Speed : 0.0f) + kWalkHomeGiveUpSeconds;
    yielder.Retarget = true;
    yielder.Changed = true;
}

// At its place the agent stands and turns back (stage AtHome, TurnAtHome); a walk back that has not reached it by
// its time ends where the agent stands.
void AdvanceWalkBack(MeshRecord& walker, float32 currentTime)
{
    if (Mathematics::GroundDistance(walker.Home, walker.Position) <= kHomeReachedMeters)
        walker.Stage = NavigationMakeWayStage::AtHome;
    else if (currentTime >= walker.Until)
        walker.Stage = NavigationMakeWayStage::ToViaCell;
    else
        return;
    if (walker.Stage == NavigationMakeWayStage::ToViaCell)
        walker.Depth = 0;
    walker.Arrive = true;
    walker.Changed = true;
}

MeshRecord TakeRecord(ECS::EntityHandle entity, const Components::NavigationAgent& agent,
                      const Components::NavigationAgentState& state, Pathfinding::NavigationWorld& navWorld,
                      float32 currentTime)
{
    MeshRecord record;
    record.Id = NavigationAgentId(entity);
    record.Map = {state.NavMapIndex, state.NavMapGeneration};
    record.Crowd = HeldCrowd(navWorld, state);
    record.Handle = record.Crowd ? state.CrowdAgentHandle : Pathfinding::kInvalidCrowdAgent;
    record.HasOrder = state.HasDestination;
    record.HoldsPlace = agent.GridBody == Components::NavigationGridBody::HoldsPlace;
    record.Stands = record.Crowd && StandsInCrowd(*record.Crowd, state, currentTime);
    record.MakeWayFor = state.MakeWayFor;
    record.Stage = state.MakeWayStage;
    record.Depth = state.MakeWayDepth;
    record.Until = state.MakeWayUntil;
    record.RetryTime = state.BlockedRetryTime;
    record.WaitFor = state.WaitFor;
    record.Radius = agent.Radius;
    record.Height = agent.Height;
    record.Speed = agent.Speed;
    record.Position = state.StepPosition;
    record.Home = state.MakeWayPlace;
    record.Goal = state.CrowdGoal;
    return record;
}

void Apply(const MeshRecord& record, Components::NavigationAgentState& state)
{
    if (record.Depth != 0 && state.MakeWayDepth == 0)
        state.MakeWayHomeYaw = state.StepYaw;
    state.MakeWayFor = record.MakeWayFor;
    state.MakeWayStage = record.Stage;
    state.MakeWayDepth = record.Depth;
    state.MakeWayUntil = record.Until;
    state.MakeWayPlace = record.Home;
    state.BlockedRetryTime = record.RetryTime;
    state.WaitFor = record.WaitFor;
    if (record.Retarget)
        state.CrowdGoal = record.Goal;
    if (!record.Crowd)
        return;
    if (record.Retarget)
        record.Crowd->SetAgentTarget(record.Handle, record.Goal);
    if (record.Arrive)
        record.Crowd->MarkAgentArrived(record.Handle);
}

} // namespace

bool MakesWayInCrowd(const Components::NavigationAgentState& state)
{
    return MakesWay(state.HasDestination, state.MakeWayFor, state.MakeWayStage);
}

bool StandsInCrowd(const Pathfinding::CrowdManager& crowd, const Components::NavigationAgentState& state,
                   float32 currentTime)
{
    return currentTime >= state.BlockedRetryTime &&
           crowd.GetAgentStalledSeconds(state.CrowdAgentHandle) >= kBlockedRetrySeconds;
}

void ResolveMeshMakeWay(ECS::World& world, Pathfinding::NavigationWorld& navWorld, float32 currentTime)
{
    Memory::ScratchScope scratch;
    std::pmr::vector<MeshRecord> records{&scratch.Resource()};
    world.Query<ECS::Read<Components::NavigationAgent>, ECS::Read<Components::NavigationAgentState>>().Each(
        [&](ECS::EntityHandle entity, const Components::NavigationAgent& agent, const Components::NavigationAgentState& state)
        {
            if (navWorld.GetCrowd({state.NavMapIndex, state.NavMapGeneration}))
                records.push_back(TakeRecord(entity, agent, state, navWorld, currentTime));
        });
    std::sort(records.begin(), records.end(), [](const MeshRecord& first, const MeshRecord& second) { return first.Id < second.Id; });

    for (MeshRecord& record : records)
        if (!record.HasOrder && record.MakeWayFor != 0)
            DecideEnd(record, records, currentTime);
    for (MeshRecord& record : records)
        if (WalksBack(record) && !record.Retarget)
            AdvanceWalkBack(record, currentTime);
    std::pmr::vector<Decider> deciders{&scratch.Resource()};
    TakeTurns(records, deciders, currentTime);
    FindStandersInWay(records, deciders);
    for (const Decider& decider : deciders)
        DecideForStandingAgent(decider, records, navWorld, currentTime);

    world.Query<ECS::Read<Components::NavigationAgent>, ECS::Write<Components::NavigationAgentState>>().Each(
        [&](ECS::EntityHandle entity, const Components::NavigationAgent&, Components::NavigationAgentState& state)
        {
            if (const MeshRecord* record = FindRecord(records, NavigationAgentId(entity)); record && record->Changed)
                Apply(*record, state);
        });
}

} // namespace GameEngine::PathfindingECS
