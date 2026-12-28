#include "NavigationMakeWay.h"
#include "Components/Navigation/NavigationAgent.h"
#include "PathfindingECS/Components/NavigationAgentState.h"
#include "Systems/Navigation/NavigationAgentReservations.h"
#include "Systems/Navigation/NavigationMakeWaySearch.h"
#include "Systems/Navigation/NavigationStandingMakeWay.h"
#include "Systems/Navigation/NavigationStepPosition.h"
#include "ECS/Query.h"
#include "Mathematics/Geometry.h"
#include "Memory/ScratchScope.h"
#include "Pathfinding/GridMap.h"
#include "Pathfinding/NavigationWorld.h"
#include "Pathfinding/PathBuffer.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <memory_resource>
#include <optional>
#include <span>
#include <vector>

namespace GameEngine::PathfindingECS
{

using namespace MakeWay;

namespace
{

// The agent that blocks `record` this step, on the same map; null when it is not refused, not known, or holds no
// cells: a hold (WaitFor) or the old cells of a walker set to No Cells name it, but it blocks nobody.
Record* Blocker(std::span<Record> records, const Record& record)
{
    if (record.BlockedBy == 0)
        return nullptr;
    Record* blocker = FindRecord(records, record.BlockedBy);
    if (!blocker || blocker->NoCells || blocker->MapIndex != record.MapIndex || blocker->MapGeneration != record.MapGeneration)
        return nullptr;
    return blocker;
}

Record TakeRecord(ECS::EntityHandle entity, const Components::NavigationAgent& agent,
                  const Components::NavigationAgentState& state, const Pathfinding::GridMap& grid)
{
    const Pathfinding::GridSettings& settings = grid.GetSettings();
    Record record;
    record.Id = NavigationAgentId(entity);
    record.BlockedBy = state.BlockedBy;
    record.LastBlockedBy = state.LastBlockedBy;
    record.MakeWayFor = state.MakeWayFor;
    record.MakeWayVia = state.MakeWayVia;
    record.MakeWayCell = state.MakeWayCell;
    record.MakeWayLeg = state.MakeWayLeg;
    record.MakeWayUntil = state.MakeWayUntil;
    record.MakeWayStage = state.MakeWayStage;
    record.BlockedRetryTime = state.BlockedRetryTime;
    record.DestinationHolder = state.DestinationHolder;
    record.MapIndex = state.NavMapIndex;
    record.MapGeneration = state.NavMapGeneration;
    record.Walking = state.HasDestination;
    record.HoldPlace = agent.GridBody == Components::NavigationGridBody::HoldsPlace;
    record.NoCells = agent.GridBody == Components::NavigationGridBody::NoCells;
    record.MakeWayDepth = state.MakeWayDepth;
    record.MakeWayHome = state.MakeWayHome;
    record.Radius = agent.Radius;
    record.Speed = agent.Speed;
    record.Position = settings.ToLocal(state.StepPosition);
    record.Waypoint = settings.ToLocal(state.CurrentWaypoint);
    record.NextWaypoint = settings.ToLocal(state.NextWaypoint);
    record.Destination = settings.ToLocal(state.Destination);
    record.Path = {state.PathIndex, state.PathGeneration};
    record.PathPoint = state.CurrentPathPointIndex;
    grid.LocalToCell(record.Position, record.CellX, record.CellZ);
    return record;
}

// True when the footprint of `passer`, where it stands, holds the via cell of `yielder`.
bool StandsInViaCell(const Pathfinding::GridMap& grid, const Record& yielder, const Record& passer)
{
    if (passer.MapIndex != yielder.MapIndex || passer.MapGeneration != yielder.MapGeneration)
        return false;
    uint32 viaX = 0;
    uint32 viaZ = 0;
    grid.CellFromIndex(yielder.MakeWayVia, viaX, viaZ);
    const int32 reach = static_cast<int32>(grid.FootprintRadiusInCells(passer.Radius));
    return std::abs(static_cast<int32>(passer.CellX) - static_cast<int32>(viaX)) <= reach &&
           std::abs(static_cast<int32>(passer.CellZ) - static_cast<int32>(viaZ)) <= reach;
}

// Ends the make-way of `yielder` at MakeWayUntil, or once its passer has stood in the via cell and left it, moves
// on no more (MovesOn), or is gone. The passer's destination does not count: a route can turn back past the aside cell.
// A yielder with no order then walks back to its home.
void DecideGoBack(std::span<Record> records, Record& yielder, const Pathfinding::GridMap& grid,
                  std::pmr::vector<PickedCell>& picked, float32 currentTime)
{
    using Components::NavigationMakeWayStage;
    const Record* passer = FindRecord(records, yielder.MakeWayFor);
    const bool movesOn = passer && MovesOn(*passer);
    bool goneBy = false;
    if (movesOn && currentTime < yielder.MakeWayUntil)
    {
        const bool inViaCell = StandsInViaCell(grid, yielder, *passer);
        goneBy = yielder.MakeWayStage == NavigationMakeWayStage::PasserInViaCell && !inViaCell;
        if (inViaCell)
            yielder.MakeWayStage = NavigationMakeWayStage::PasserInViaCell;
    }
    if (!MakeWayEnds(movesOn, goneBy, yielder.MakeWayUntil, currentTime))
    {
        picked.push_back({yielder.MapIndex, yielder.MakeWayCell});
        return;
    }
    yielder.Choice = Decision::GoBack;
    if (!yielder.Walking && yielder.MakeWayDepth != 0)
        StartWalkHome(yielder, grid, currentTime);
}

// On its leg cell's center, a back-out takes as its next leg the first cell of the shortest walk to MakeWayCell:
// one search per cell walked. With no walk, an agent with an order ends its make-way; an agent with no order
// stands on its leg until a walk opens or DecideGoBack ends it, as its passer may still step aside.
void AdvanceLeg(std::span<Record> records, Record& yielder, const Pathfinding::GridMap& grid,
                std::span<const PickedCell> picked, BackOutLists& lists, float32 currentTime)
{
    if (yielder.Choice == Decision::GoBack || yielder.MakeWayStage == Components::NavigationMakeWayStage::ToViaCell ||
        yielder.MakeWayStage == Components::NavigationMakeWayStage::ToWalkStart || yielder.MakeWayLeg == yielder.MakeWayCell)
        return;
    uint32 legX = 0;
    uint32 legZ = 0;
    grid.CellFromIndex(yielder.MakeWayLeg, legX, legZ);
    if (Mathematics::GroundDistance(yielder.Position, grid.CellCenter(legX, legZ)) > kLegReachedMeters)
        return;
    const Record* passer = FindRecord(records, yielder.MakeWayFor);
    const std::size_t end = passer ? SearchWalk(grid, yielder, *passer, yielder.MakeWayLeg, yielder.MakeWayCell, {}, picked,
                                                records, currentTime, lists.Walk, lists.Visited, PasserCells::Refused)
                                   : kNoNode;
    if (end == kNoNode)
    {
        if (yielder.Walking)
            yielder.Choice = Decision::GoBack;
        return;
    }
    std::size_t step = end;
    while (lists.Walk[step].From != 0)
        step = lists.Walk[step].From;
    yielder.MakeWayLeg = lists.Walk[step].Cell;
}

// Of one cycle (each member blocked by the next), the member with the nearest ring cell off the route of the
// member it blocks makes way. With no ring cell, the member with the shortest back-out walk makes way along it.
// A tie goes to the higher agent id; with no walk, all members solve again.
void DecideCycle(std::span<Record* const> cycle, std::span<Record> records, Pathfinding::NavigationWorld& navWorld,
                 std::pmr::vector<PickedCell>& picked, BackOutLists& lists, float32 currentTime)
{
    Record* yielder = nullptr;
    Record* yieldFor = nullptr;
    uint32 yieldVia = 0;
    uint32 yieldCell = 0;
    uint32 yieldLeg = 0;
    float32 yieldUntil = currentTime + kMakeWayHoldSeconds;
    float32 yieldDistance = 0.0f;
    for (std::size_t i = 0; i < cycle.size(); ++i)
    {
        Record& self = *cycle[i];
        Record& blocked = *cycle[(i + cycle.size() - 1) % cycle.size()];
        const auto* grid = navWorld.GetGridMap({self.MapIndex, self.MapGeneration});
        uint32 cell = 0;
        float32 distance = 0.0f;
        if (!grid || !FindAsideCell(*grid, self, blocked, picked, currentTime, cell, distance))
            continue;
        if (!yielder || distance < yieldDistance || (distance == yieldDistance && self.Id > yielder->Id))
        {
            yielder = &self;
            yieldFor = &blocked;
            yieldVia = grid->CellIndex(self.CellX, self.CellZ);
            yieldCell = cell;
            yieldLeg = yieldVia;
            yieldDistance = distance;
        }
    }
    // The back-out search runs only for the members of a cycle that has no ring cell: no other agent pays for it.
    const bool ringCellFound = yielder != nullptr;
    uint32 yieldSteps = 0;
    lists.Pushes.clear();
    const std::size_t pickedMark = picked.size();
    for (std::size_t i = 0; !ringCellFound && i < cycle.size(); ++i)
    {
        Record& self = *cycle[i];
        Record& blocked = *cycle[(i + cycle.size() - 1) % cycle.size()];
        const auto* grid = navWorld.GetGridMap({self.MapIndex, self.MapGeneration});
        if (!grid || currentTime < self.BlockedRetryTime)
            continue;
        self.Searched = true;
        ReadRoute(*grid, navWorld.GetPathBuffer(), blocked, lists.Route);
        const uint32 start = grid->CellIndex(self.CellX, self.CellZ);
        const std::size_t end =
            SearchWalk(*grid, self, blocked, start, std::nullopt, lists.Route, picked, records, currentTime, lists.Walk,
                       lists.Visited, PasserCells::Refused);
        if (end == kNoNode)
            continue;
        const uint32 steps = lists.Walk[end].Steps;
        if (yielder && (steps > yieldSteps || (steps == yieldSteps && self.Id < yielder->Id)))
            continue;
        // The walk counts only when each body it pushes gets a cell of its own; the trial picks are undone.
        const uint32 cell = lists.Walk[end].Cell;
        const uint32 via = LastOnRouteCell(*grid, lists.Walk, end, lists.Route, blocked, start);
        BodiesOnWalk(*grid, records, self, lists.Walk, end, currentTime, lists.Trial);
        picked.push_back({self.MapIndex, cell});
        const bool room = FindPushCells(*grid, records, blocked, via, picked, lists, currentTime);
        picked.resize(pickedMark);
        if (!room)
            continue;
        yielder = &self;
        yieldFor = &blocked;
        yieldVia = via;
        yieldCell = cell;
        yieldLeg = start;
        yieldSteps = steps;
        yieldUntil = BackOutUntil(*grid, self, steps, currentTime);
        lists.Pushes.assign(lists.Trial.begin(), lists.Trial.end());
    }
    for (Record* member : cycle)
        member->Choice = yielder ? Decision::Wait : Decision::SolveAgain;
    if (!yielder)
        return;
    yielder->Choice = Decision::MakeWay;
    yielder->NewMakeWayFor = yieldFor->Id;
    yielder->NewMakeWayVia = yieldVia;
    yielder->NewMakeWayCell = yieldCell;
    yielder->NewMakeWayLeg = yieldLeg;
    yielder->NewMakeWayUntil = yieldUntil;
    yielder->NewMakeWayStage =
        ringCellFound ? Components::NavigationMakeWayStage::ToViaCell : Components::NavigationMakeWayStage::ToWalkStart;
    picked.push_back({yielder->MapIndex, yieldCell});
    const auto* grid = navWorld.GetGridMap({yielder->MapIndex, yielder->MapGeneration});
    for (const Push& push : lists.Pushes)
        MakeWayAlong(*push.Body, *yieldFor, *grid, push.Via, push.Cell, push.Until, picked, 0);
}

// Pushes the body that refused a leg of `yielder` (BlockedBy) for the same passer, along a walk of its own to a
// free cell off the passer's route. The search takes the body's retry period, as a solve does. A yielder with no
// order pushes bodies with no order too.
void PushRefuser(std::span<Record> records, const Record& yielder, Pathfinding::NavigationWorld& navWorld,
                 std::pmr::vector<PickedCell>& picked, BackOutLists& lists, float32 currentTime)
{
    if (yielder.Choice == Decision::GoBack || yielder.BlockedBy == 0)
        return;
    Record* body = FindRecord(records, yielder.BlockedBy);
    const Record* passer = FindRecord(records, yielder.MakeWayFor);
    const auto* grid = navWorld.GetGridMap({yielder.MapIndex, yielder.MapGeneration});
    if (!grid || !passer || !body || body->MakeWayFor != 0 || body->Choice != Decision::None ||
        !Pushable(body, *passer, *grid, !yielder.Walking) || currentTime < body->BlockedRetryTime)
        return;
    body->Searched = true;
    ReadRoute(*grid, navWorld.GetPathBuffer(), *passer, lists.Route);
    const std::size_t end = SearchWalk(*grid, *body, *passer, grid->CellIndex(body->CellX, body->CellZ), std::nullopt,
                                       lists.Route, picked, records, currentTime, lists.Walk, lists.Visited,
                                       PasserCells::Refused);
    if (end == kNoNode)
        return;
    MakeWayAlong(*body, *passer, *grid, LastOnRouteCell(*grid, lists.Walk, end, lists.Route, *passer, yielder.MakeWayVia),
                 lists.Walk[end].Cell, BackOutUntil(*grid, *body, lists.Walk[end].Steps, currentTime), picked,
                 yielder.MakeWayDepth);
}

// True when the agent walks back and no body refuses its step: it counts as making way. A walk back that a body
// refuses counts as standing, so the walker may make way for that body.
bool WalksHomeFreely(const Record& record)
{
    return WalksHome(record) && record.BlockedBy == 0;
}

// The choice of an agent on a chain that ends at `head`: it waits while the head makes way, walks back, stands
// aside or waits itself, so a file behind an agent that makes way keeps its path. Else it solves again.
Decision ChainChoice(const Record* head)
{
    if (!head)
        return Decision::SolveAgain;
    if (head->Choice == Decision::MakeWay || head->Choice == Decision::Wait ||
        (head->Choice == Decision::None && (head->MakeWayFor != 0 || WalksHomeFreely(*head))))
        return Decision::Wait;
    return Decision::SolveAgain;
}

// True when a chain that ends at `head` stays: the head has no destination and makes no way, or it was decided
// before (a cycle's member or another chain's) and its own chain stays. A head that is not known does not stay.
bool ChainStays(const Record* head)
{
    if (!head)
        return false;
    if (head->Choice != Decision::None)
        return head->Stays;
    return !head->Walking && head->MakeWayFor == 0 && !WalksHomeFreely(*head);
}

bool WayOutEntersBody(const Pathfinding::GridMap& grid, const Record& record, const Record& body);

// A walker with an order that a walker with no order refuses a second time in a row, and whose way out still
// enters that walker's cells, makes that walker make way at depth 1 (NavigationStandingMakeWay.cpp). The first
// refusal solves the path again, which goes round the standing walker when the way round is short.
void TryStandingMakeWay(Record& refused, Record& stander, std::span<Record> records,
                        Pathfinding::NavigationWorld& navWorld, std::pmr::vector<PickedCell>& picked,
                        BackOutLists& lists, float32 currentTime)
{
    if (!refused.Walking || refused.BlockedBy != stander.Id || refused.BlockedBy != refused.LastBlockedBy)
        return;
    const auto* grid = navWorld.GetGridMap({refused.MapIndex, refused.MapGeneration});
    if (grid && WayOutEntersBody(*grid, refused, stander))
        DecideStandingMakeWay(stander, refused, DepthOfStandingMakeWay(true, false, 0), records, navWorld, picked, lists,
                              currentTime);
}

// Walks each refused agent's chain of blockers in agent id order; a walk that meets itself closes a cycle.
// An agent that makes way or walks back ends a chain and is never a cycle member: its make-way holds. A chain
// whose head stands with no order may make the head make way. Its lists take their memory from `memory`.
void DecideRefused(std::span<Record> records, Pathfinding::NavigationWorld& navWorld,
                   std::pmr::vector<PickedCell>& picked, BackOutLists& lists, std::pmr::memory_resource& memory,
                   float32 currentTime)
{
    std::pmr::vector<Record*> walk{&memory};
    std::pmr::vector<Record*> cycle{&memory};
    for (std::size_t start = 0; start < records.size(); ++start)
    {
        if (records[start].BlockedBy == 0 || MakesWay(records[start]) || records[start].Walk != 0)
            continue;
        const uint32 walkId = static_cast<uint32>(start) + 1;
        walk.clear();
        Record* node = &records[start];
        while (node && node->BlockedBy != 0 && !MakesWay(*node) && node->Walk == 0 && node->Choice == Decision::None)
        {
            node->Walk = walkId;
            walk.push_back(node);
            node = Blocker(records, *node);
        }
        if (!node || node->Walk != walkId)
            continue;
        cycle.assign(std::find(walk.begin(), walk.end(), node), walk.end());
        DecideCycle(cycle, records, navWorld, picked, lists, currentTime);
        for (Record* member : cycle)
            member->Stays = true;
    }
    std::pmr::vector<Record*> chain{&memory};
    for (Record& record : records)
    {
        chain.clear();
        Record* node = &record;
        while (node && node->BlockedBy != 0 && !MakesWay(*node) && node->Choice == Decision::None)
        {
            chain.push_back(node);
            node = Blocker(records, *node);
        }
        if (!chain.empty() && node)
            TryStandingMakeWay(*chain.back(), *node, records, navWorld, picked, lists, currentTime);
        const Decision choice = ChainChoice(node);
        const bool stays = ChainStays(node);
        const bool headStands = choice == Decision::SolveAgain && node && !node->Walking;
        for (Record* member : chain)
        {
            // The head leaves through this walker's cell, and the walker steps aside for it.
            if (member->Choice == Decision::MakeWay)
                continue;
            member->Choice = choice;
            member->Stays = stays;
            member->FirstRefusalByStandingBody = headStands && member->BlockedBy != member->LastBlockedBy;
        }
    }
    DecideWalkBackRefusals(records, navWorld, picked, lists, currentTime);
}

// An agent refused by the holder of its destination cell waits while that holder makes way, and one retry
// period more: a back-out can hold longer than Pathfinding::kDestinationHolderWaitSeconds. A holder that goes back
// sets none.
void ExtendDestinationWaits(std::span<Record> records)
{
    for (Record& record : records)
    {
        if (record.BlockedBy == 0 || record.BlockedBy != record.DestinationHolder)
            continue;
        const Record* holder = FindRecord(records, record.BlockedBy);
        if (!holder || holder->NoCells || holder->Choice == Decision::GoBack)
            continue;
        if (holder->Choice == Decision::MakeWay)
            record.HolderWaitUntil = holder->NewMakeWayUntil + kBlockedRetrySeconds;
        else if (holder->MakeWayFor != 0)
            record.HolderWaitUntil = holder->MakeWayUntil + kBlockedRetrySeconds;
    }
}

void Apply(const Record& record, Components::NavigationAgentState& state, float32 currentTime)
{
    state.LastBlockedBy = record.BlockedBy;
    state.BlockedBy = 0;
    state.MakeWayStage = record.MakeWayStage;
    state.MakeWayLeg = record.MakeWayLeg;
    state.MakeWayUntil = record.MakeWayUntil;
    state.MakeWayDepth = record.MakeWayDepth;
    switch (record.Choice)
    {
    case Decision::MakeWay:
        state.MakeWayFor = record.NewMakeWayFor;
        state.MakeWayVia = record.NewMakeWayVia;
        state.MakeWayCell = record.NewMakeWayCell;
        state.MakeWayLeg = record.NewMakeWayLeg;
        state.MakeWayUntil = record.NewMakeWayUntil;
        state.MakeWayStage = record.NewMakeWayStage;
        state.MakeWayDepth = record.NewMakeWayDepth;
        // A walker with no order keeps the home and the facing it had before its first make-way.
        if (record.NewMakeWayDepth != 0 && record.MakeWayDepth == 0)
            state.MakeWayHomeYaw = state.StepYaw;
        if (record.NewMakeWayDepth != 0)
            state.MakeWayHome = record.NewMakeWayHome;
        break;
    case Decision::GoBack:
        state.MakeWayFor = 0;
        // A walker with no order walks back (StartWalkHome): it has no path to solve.
        if (record.Walking)
            state.PathDirty = true;
        break;
    case Decision::SolveAgain:
        // The first refusal by a body that stands with no destination solves at once and takes the retry period.
        if (record.FirstRefusalByStandingBody)
        {
            state.BlockedRetryTime = currentTime + kBlockedRetrySeconds;
            state.PathDirty = true;
        }
        else if (TakeBlockedRetry(state, currentTime))
        {
            state.PathDirty = true;
        }
        break;
    case Decision::None:
    case Decision::Wait:
        break;
    }
    // A back-out search takes the agent's retry period, as a solve does.
    if (record.Searched)
        state.BlockedRetryTime = currentTime + kBlockedRetrySeconds;
    state.DestinationWaitUntil = std::max(state.DestinationWaitUntil, record.HolderWaitUntil);
}

// The agent's way out of its own cell: the first of its waypoint and next waypoint that lies outside that cell, or
// none. After a solve the first waypoint is the agent's own cell's center, so the way out is the next one.
std::optional<Mathematics::Vector3> WayOutOfCell(const Pathfinding::GridMap& grid, const Record& record)
{
    for (const Mathematics::Vector3& point : {record.Waypoint, record.NextWaypoint})
    {
        uint32 cellX = 0;
        uint32 cellZ = 0;
        if (!grid.LocalToCell(point, cellX, cellZ) || cellX != record.CellX || cellZ != record.CellZ)
            return point;
    }
    return std::nullopt;
}

// The width, as a fraction of the cell, added to each side of a cell's box. A segment that touches a border or a
// corner of a body's cell enters it: the path solver refuses a diagonal step past a standing body's corner as at a
// wall. Where float rounds the borders, the width makes a touch count up to about 8,000 cells from the grid's origin.
constexpr float32 kTouchToleranceInCells = 1.0e-3f;

// Half the height of each cell's box. The segment lies at height 0, so any range that holds 0 does.
constexpr float32 kFlatBoxHalfHeight = 1.0f;

// True when the segment from `from` to `to` (grid-local) touches a cell that `body` stamps (kTouchToleranceInCells):
// its cell and the cells of its footprint radius, each the rectangle that LocalToCell maps to it. These refuse a step.
bool SegmentEntersBodyCells(const Pathfinding::GridMap& grid, const Mathematics::Vector3& from,
                            const Mathematics::Vector3& to, const Record& body)
{
    const float32 touchTolerance = grid.GetSettings().CellSize * kTouchToleranceInCells;
    const float32 halfWidth = grid.GetSettings().CellSize * 0.5f + touchTolerance;
    const float32 halfDepth = (grid.CellCenter(0, 1).z - grid.CellCenter(0, 0).z) * 0.5f + touchTolerance;
    const Mathematics::Ray3D segment{{from.x, 0.0f, from.z}, {to.x - from.x, 0.0f, to.z - from.z}};
    const int32 footprint = static_cast<int32>(grid.FootprintRadiusInCells(body.Radius));
    for (int32 dz = -footprint; dz <= footprint; ++dz)
    {
        for (int32 dx = -footprint; dx <= footprint; ++dx)
        {
            const int32 cellX = static_cast<int32>(body.CellX) + dx;
            const int32 cellZ = static_cast<int32>(body.CellZ) + dz;
            if (cellX < 0 || cellZ < 0 || !grid.IsValidCell(static_cast<uint32>(cellX), static_cast<uint32>(cellZ)))
                continue;
            const Mathematics::Vector3 center = grid.CellCenter(static_cast<uint32>(cellX), static_cast<uint32>(cellZ));
            const Mathematics::AABB cell{{center.x - halfWidth, -kFlatBoxHalfHeight, center.z - halfDepth},
                                         {center.x + halfWidth, kFlatBoxHalfHeight, center.z + halfDepth}};
            float32 enter = 0.0f;
            float32 leave = 0.0f;
            if (Mathematics::IntersectRayAABB(segment, cell, enter, leave) && enter <= 1.0f)
                return true;
        }
    }
    return false;
}

// The body that `record` holds at its cell's center for (NavigationAgentState::WaitFor), or 0: its blocker, while it
// solves again, its chain stays, and its way out passes within the two radii of the blocker ahead and touches a cell
// the blocker stamps (a way out through none of its cells is not refused). An id with no record gives no hold.
uint32 HoldFor(std::span<Record> records, const Record& record, Pathfinding::NavigationWorld& navWorld)
{
    if (record.Choice != Decision::SolveAgain || !record.Stays)
        return 0;
    const Record* blocker = Blocker(records, record);
    const auto* grid = navWorld.GetGridMap({record.MapIndex, record.MapGeneration});
    if (!blocker || !grid)
        return 0;
    return WayOutEntersBody(*grid, record, *blocker) ? blocker->Id : 0;
}

// True when the way out of `record`'s cell passes within the two radii of `body` ahead of it and touches a cell
// that `body` stamps.
bool WayOutEntersBody(const Pathfinding::GridMap& grid, const Record& record, const Record& body)
{
    const std::optional<Mathematics::Vector3> wayOut = WayOutOfCell(grid, record);
    if (!wayOut)
        return false;
    using Mathematics::GroundPoint;
    const Mathematics::Vector2 center = GroundPoint(grid.CellCenter(record.CellX, record.CellZ));
    const Mathematics::Vector2 bodyAt = GroundPoint(body.Position);
    if (Mathematics::Vector2::Dot(bodyAt - center, GroundPoint(*wayOut) - center) <= 0.0f)
        return false;
    const float32 distance = Mathematics::DistanceToSegment(bodyAt, center, GroundPoint(*wayOut));
    if (distance >= record.Radius + body.Radius)
        return false;
    return SegmentEntersBodyCells(grid, grid.CellCenter(record.CellX, record.CellZ), *wayOut, body);
}

} // namespace

bool TakeBlockedRetry(Components::NavigationAgentState& state, float32 currentTime)
{
    if (currentTime < state.BlockedRetryTime)
        return false;
    state.BlockedRetryTime = currentTime + kBlockedRetrySeconds;
    return true;
}

bool WaitForDestinationHolder(Components::NavigationAgentState& state, uint32 holder, float32 currentTime)
{
    if (state.DestinationHolder != holder)
    {
        state.DestinationHolder = holder;
        state.DestinationWaitUntil = currentTime + Pathfinding::kDestinationHolderWaitSeconds;
    }
    return currentTime < state.DestinationWaitUntil;
}

bool StepToOwnCellCenter(const Components::NavigationAgent& agent, Components::NavigationAgentState& state,
                         const Mathematics::WorldPosition& center, float32 deltaTime)
{
    const Mathematics::Vector3 offset = center - state.StepPosition;
    const float32 distance = offset.Length();
    const float32 reach = agent.Speed * deltaTime;
    if (distance <= reach)
    {
        state.StepPosition = center;
        return true;
    }
    if (distance > kSamePointMeters)
    {
        state.Velocity = offset * (agent.Speed / distance);
        state.StepPosition = state.StepPosition + offset * (reach / distance);
    }
    return false;
}

namespace
{

// Ends a make-way or a walk back where the agent stands: an agent with an order solves its path again, one with
// no order has no home.
void EndMakeWayHere(Components::NavigationAgentState& state)
{
    state.MakeWayFor = 0;
    state.MakeWayDepth = 0;
    state.MakeWayStage = Components::NavigationMakeWayStage::ToViaCell;
    if (state.HasDestination)
        state.PathDirty = true;
}

} // namespace

bool TurnAtHome(const Components::NavigationAgent& agent, Components::NavigationAgentState& state, float32 deltaTime)
{
    if (state.HasDestination || state.MakeWayFor != 0 || state.MakeWayStage != Components::NavigationMakeWayStage::AtHome)
        return false;
    if (TurnTowardYaw(agent, state, state.MakeWayHomeYaw, deltaTime))
    {
        state.MakeWayStage = Components::NavigationMakeWayStage::ToViaCell;
        state.MakeWayDepth = 0;
    }
    return true;
}

void StepAside(ECS::EntityHandle entity, const Components::NavigationAgent& agent,
               Components::NavigationAgentState& state, Pathfinding::NavigationWorld& navWorld, float32 deltaTime,
               float32 currentTime)
{
    state.Velocity = {};
    auto* grid = navWorld.GetGridMap({state.NavMapIndex, state.NavMapGeneration});
    if (!grid)
    {
        EndMakeWayHere(state);
        return;
    }
    // From its cell's center, not from where it stands: FindAsideCell judged that line, and a line from
    // an off-center start can cut the corner of a held cell between the judge's quarter-cell samples.
    const bool ringMakeWay = state.MakeWayStage == Components::NavigationMakeWayStage::ToViaCell;
    const bool firstLeg = ringMakeWay || state.MakeWayStage == Components::NavigationMakeWayStage::ToWalkStart;
    uint32 cellX = 0;
    uint32 cellZ = 0;
    grid->CellFromIndex(state.MakeWayLeg, cellX, cellZ);
    const Pathfinding::GridSettings& settings = grid->GetSettings();
    // An outside move (a script sets the Transform) can put the agent off the line FindAsideCell judged:
    // out of its own cell on the first leg, or behind a wall on a later one. The make-way then ends. The
    // first leg tests no wall: it stays in the agent's own open cell, also when the agent stands near a corner.
    const Mathematics::Vector3 here = settings.ToLocal(state.StepPosition);
    const float32 sweepRadius = settings.Type == Pathfinding::GridType::Square ? agent.Radius : 0.0f;
    uint32 atX = 0;
    uint32 atZ = 0;
    if (!grid->LocalToCell(here, atX, atZ) || (firstLeg && grid->CellIndex(atX, atZ) != state.MakeWayLeg) ||
        (!firstLeg && !grid->IsSegmentClear(here, grid->CellCenter(cellX, cellZ), sweepRadius)))
    {
        EndMakeWayHere(state);
        StampNavigationAgentOccupancy(entity, agent, state, state.StepPosition, currentTime);
        return;
    }
    const auto target = settings.ToWorld(grid->CellCenter(cellX, cellZ));
    if (firstLeg)
    {
        if (StepToOwnCellCenter(agent, state, target, deltaTime))
        {
            state.MakeWayStage = Components::NavigationMakeWayStage::ToAsideCell;
            // A make-way to a ring cell walks one straight leg to its aside cell; a back-out's next leg is the
            // pass's (ResolveRefusals), also when its via cell is its own cell.
            if (ringMakeWay)
                state.MakeWayLeg = state.MakeWayCell;
        }
        StampNavigationAgentOccupancy(entity, agent, state, state.StepPosition, currentTime);
        return;
    }
    const Mathematics::Vector3 offset = target - state.StepPosition;
    const float32 distance = offset.Length();
    const float32 reach = agent.Speed * deltaTime;
    if (distance > kSamePointMeters)
    {
        const Mathematics::WorldPosition next = state.StepPosition + offset * (std::min(reach, distance) / distance);
        uint32 hereX = 0;
        uint32 hereZ = 0;
        uint32 nextX = 0;
        uint32 nextZ = 0;
        const bool sameCell = grid->LocalToCell(settings.ToLocal(state.StepPosition), hereX, hereZ) &&
                              grid->LocalToCell(settings.ToLocal(next), nextX, nextZ) && hereX == nextX && hereZ == nextZ;
        if (sameCell || !grid->IsOccupiedByOther(nextX, nextZ, NavigationAgentId(entity), currentTime))
        {
            state.Velocity = offset * (agent.Speed / distance);
            state.StepPosition = next;
        }
        else
        {
            // The pass pushes the body that refuses the leg (ResolveRefusals).
            state.BlockedBy = grid->GetCellReservation(nextX, nextZ).AgentId;
        }
    }
    StampNavigationAgentOccupancy(entity, agent, state, state.StepPosition, currentTime);
}

namespace
{

// A new hold takes its first step toward the cell's center in the step of the refusal, so the agent does not stand
// that step at the edge where it was refused. The step stays in the agent's own cell, so its stamp holds the same
// cells.
void StepBackIntoHold(ECS::EntityHandle entity, const Components::NavigationAgent& agent,
                      Components::NavigationAgentState& state, const Record& record,
                      Pathfinding::NavigationWorld& navWorld, float32 deltaTime, float32 currentTime)
{
    const auto* grid = navWorld.GetGridMap({record.MapIndex, record.MapGeneration});
    if (!grid)
        return;
    StepToOwnCellCenter(agent, state, grid->GetSettings().ToWorld(grid->CellCenter(record.CellX, record.CellZ)), deltaTime);
    state.Velocity = {};
    StampNavigationAgentOccupancy(entity, agent, state, state.StepPosition, currentTime);
}

// Writes the pass's decision for one agent into its state, and its hold (WaitFor) with a new hold's first step. An
// agent with no record (not on a grid) keeps no refusal, and no hold unless a crowd holds it: ResolveMeshMakeWay
// owns the hold of a crowd agent.
void ApplyRecordAndHold(ECS::EntityHandle entity, const Components::NavigationAgent& agent,
                        Components::NavigationAgentState& state, std::span<Record> records,
                        Pathfinding::NavigationWorld& navWorld, float32 deltaTime, float32 currentTime)
{
    if (const Record* record = FindRecord(records, NavigationAgentId(entity)))
    {
        Apply(*record, state, currentTime);
        const bool held = state.WaitFor != 0;
        state.WaitFor = HoldFor(records, *record, navWorld);
        if (state.WaitFor != 0 && !held)
            StepBackIntoHold(entity, agent, state, *record, navWorld, deltaTime, currentTime);
    }
    else
    {
        state.BlockedBy = state.LastBlockedBy = 0;
        if (state.CrowdAgentHandle < 0)
            state.WaitFor = 0;
    }
}

} // namespace

void ResolveRefusals(ECS::World& world, Pathfinding::NavigationWorld& navWorld, float32 deltaTime, float32 currentTime)
{
    Memory::ScratchScope scratch;
    std::pmr::vector<Record> records{&scratch.Resource()};
    world.Query<ECS::Read<Components::NavigationAgent>, ECS::Read<Components::NavigationAgentState>>().Each(
        [&](ECS::EntityHandle entity, const Components::NavigationAgent& agent, const Components::NavigationAgentState& state)
        {
            // A body with no cells takes a record too (Record::NoCells): it passes, asks the agents in its way to make
            // way, and ends a make-way it had at the switch. It never blocks, is never pushed and never makes way.
            if (const auto* grid = navWorld.GetGridMap({state.NavMapIndex, state.NavMapGeneration}))
                records.push_back(TakeRecord(entity, agent, state, *grid));
        });
    std::sort(records.begin(), records.end(), [](const Record& first, const Record& second) { return first.Id < second.Id; });

    std::pmr::vector<PickedCell> picked{&scratch.Resource()};
    BackOutLists lists{scratch.Resource()};
    for (Record& record : records)
        if (const auto* grid = navWorld.GetGridMap({record.MapIndex, record.MapGeneration}); grid && record.MakeWayFor != 0)
            DecideGoBack(records, record, *grid, picked, currentTime);
    // Every held cell is picked before a leg is searched: a walk goes round the cells that others hold.
    for (Record& record : records)
    {
        if (const auto* grid = navWorld.GetGridMap({record.MapIndex, record.MapGeneration}); grid && record.MakeWayFor != 0)
        {
            AdvanceLeg(records, record, *grid, picked, lists, currentTime);
            PushRefuser(records, record, navWorld, picked, lists, currentTime);
        }
    }
    AdvanceWalksHome(records, navWorld, lists, currentTime);
    DecideRefused(records, navWorld, picked, lists, scratch.Resource(), currentTime);
    ExtendDestinationWaits(records);

    world.Query<ECS::Read<Components::NavigationAgent>, ECS::Write<Components::NavigationAgentState>>().Each(
        [&](ECS::EntityHandle entity, const Components::NavigationAgent& agent, Components::NavigationAgentState& state)
        { ApplyRecordAndHold(entity, agent, state, records, navWorld, deltaTime, currentTime); });
}

} // namespace GameEngine::PathfindingECS
