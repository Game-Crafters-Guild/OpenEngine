#include "NavigationMakeWay.h"
#include "Components/Navigation/NavigationAgent.h"
#include "PathfindingECS/Components/NavigationAgentState.h"
#include "PathfindingECS/Systems/NavigationWorldHooks.h"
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

namespace
{

// A blocked agent that does not get way solves again at most once in this time: often enough to take
// a way that opens, rarely enough that a stand-off costs no solve budget.
constexpr float32 kBlockedRetrySeconds = 1.0f;
// The longest an agent stands aside for one other: an agent that has not passed by then is not coming.
constexpr float32 kMakeWayHoldSeconds = 2.0f;
// The retry periods an agent waits for a body with a destination to leave its destination cell. Three
// periods outlast the 2 s hold of a ring make-way by one; a holder that makes way is waited for longer.
constexpr int32 kDestinationHolderRetries = 3;
// Rings of cells round an agent's cell that it looks in for a cell to make way to.
constexpr int32 kMakeWayRings = 3;
// The cells a back-out search expands at most: a corridor longer than this has no back-out.
constexpr std::size_t kBackOutCells = 64;
// An agent within this distance of a leg cell's center has reached it.
constexpr float32 kLegReachedMeters = 1.0e-3f;
// Two points closer than this on the ground are one point: no direction joins them.
constexpr float32 kSamePointMeters = 1.0e-6f;
// MoveClearOfBodies samples a move at this fraction of a cell.
constexpr float32 kBodySampleCells = 0.25f;

enum class Decision : uint8
{
    None,
    Wait,
    SolveAgain,
    MakeWay,
    GoBack,
};

// One agent's place and route at the end of the step, in offsets from its grid's origin.
struct Record
{
    uint32 Id = 0;
    uint32 BlockedBy = 0;
    uint32 LastBlockedBy = 0;
    uint32 MakeWayFor = 0;
    uint32 MakeWayVia = 0;
    uint32 MakeWayCell = 0;
    // Read from the state; the pass moves it on to the next cell of a back-out's walk.
    uint32 MakeWayLeg = 0;
    float32 MakeWayUntil = 0.0f;
    // Read from the state; the decision moves it on when the agent it makes way for stands in the via cell.
    Components::NavigationMakeWayStage MakeWayStage = Components::NavigationMakeWayStage::ToViaCell;
    float32 BlockedRetryTime = 0.0f;
    uint32 DestinationHolder = 0;
    uint32 MapIndex = 0;
    uint32 MapGeneration = 0;
    uint32 CellX = 0;
    uint32 CellZ = 0;
    bool Walking = false;
    float32 Radius = 0.0f;
    float32 Speed = 0.0f;
    Mathematics::Vector3 Position;
    Mathematics::Vector3 Waypoint;
    Mathematics::Vector3 NextWaypoint;
    Mathematics::Vector3 Destination;
    Pathfinding::PathHandle Path;
    uint32 PathPoint = 0;
    // Written by the decision.
    Decision Choice = Decision::None;
    uint32 NewMakeWayFor = 0;
    uint32 NewMakeWayVia = 0;
    uint32 NewMakeWayCell = 0;
    uint32 NewMakeWayLeg = 0;
    float32 NewMakeWayUntil = 0.0f;
    Components::NavigationMakeWayStage NewMakeWayStage = Components::NavigationMakeWayStage::ToViaCell;
    // The decision ran a back-out search for this agent; it takes the agent's retry period.
    bool Searched = false;
    // The agent waits for its destination holder, which makes way, at least until this time; 0: no such wait.
    float32 HolderWaitUntil = 0.0f;
    uint32 Walk = 0;
    // Written by the decision for a refused agent: its chain of blockers ends at a body that stays (no destination,
    // no make-way) or closes a cycle. A blocker that walks on is not waited for (HoldFor).
    bool Stays = false;
    // The chain's head stands with no destination and this step's blocker is not LastBlockedBy, the blocker of the
    // last pass.
    bool FirstRefusalByStandingBody = false;
};

struct PickedCell
{
    uint32 MapIndex = 0;
    uint32 Cell = 0;
};

// A cell that a back-out search reached, and the node it was reached from.
struct WalkNode
{
    uint32 Cell = 0;
    uint32 From = 0;
    uint32 Steps = 0;
};

constexpr std::size_t kNoNode = ~std::size_t{0};

// A walk's node is at most kBackOutCells steps from its start, as each node's parent is one of the first
// kBackOutCells nodes, and a step moves at most one cell on each axis: its cells lie in this square round the start.
constexpr std::size_t kWalkWindowSide = 2 * kBackOutCells + 1;
constexpr std::size_t kWalkWindowWords = (kWalkWindowSide * kWalkWindowSide + 63) / 64;

// A body on a back-out's walk that is pushed for the same passer: where the walk meets it, and its own walk.
struct Push
{
    Record* Body = nullptr;
    uint32 Steps = 0;
    uint32 Via = 0;
    uint32 Cell = 0;
    float32 Until = 0.0f;
};

// The back-out's lists, in the pass's scratch memory: a member's walk, a pushed body's walk, the passer's
// route, the pushes of the member in hand and those of the chosen yielder, and the visited marks of one search.
struct BackOutLists
{
    explicit BackOutLists(std::pmr::memory_resource& memory)
        : Walk{&memory}, PushWalk{&memory}, Route{&memory}, Trial{&memory}, Pushes{&memory},
          Visited(kWalkWindowWords, 0, &memory)
    {
    }
    std::pmr::vector<WalkNode> Walk;
    std::pmr::vector<WalkNode> PushWalk;
    std::pmr::vector<Mathematics::Vector3> Route;
    std::pmr::vector<Push> Trial;
    std::pmr::vector<Push> Pushes;
    // One bit for each cell of the kWalkWindowSide square round the start of the search in hand.
    std::pmr::vector<uint64> Visited;
};

// Marks the cell visited in a search from (startX, startZ). Returns false when it was marked already.
bool MarkVisited(std::span<uint64> visited, uint32 startX, uint32 startZ, uint32 cellX, uint32 cellZ)
{
    const int64 column = static_cast<int64>(cellX) - static_cast<int64>(startX) + static_cast<int64>(kBackOutCells);
    const int64 row = static_cast<int64>(cellZ) - static_cast<int64>(startZ) + static_cast<int64>(kBackOutCells);
    assert(column >= 0 && row >= 0 && column < static_cast<int64>(kWalkWindowSide) &&
           row < static_cast<int64>(kWalkWindowSide) && "NavigationMakeWay: a walk left its window");
    const std::size_t bit = static_cast<std::size_t>(row) * kWalkWindowSide + static_cast<std::size_t>(column);
    const uint64 mask = uint64{1} << (bit % 64);
    if ((visited[bit / 64] & mask) != 0)
        return false;
    visited[bit / 64] |= mask;
    return true;
}

// True when a body at `cell` stays clear of the route of `other`: its position to its next two
// waypoints, and the line from its cell on through `self`'s cell, which it walks to.
bool OffRoute(const Pathfinding::GridMap& grid, const Mathematics::Vector3& cell, const Record& self, const Record& other)
{
    using Mathematics::GroundPoint;
    const float32 cellSize = grid.GetSettings().CellSize;
    const float32 clearance = 0.5f * cellSize + other.Radius;
    const Mathematics::Vector2 point = GroundPoint(cell);
    if (Mathematics::DistanceToSegment(point, GroundPoint(other.Position), GroundPoint(other.Waypoint)) <= clearance ||
        Mathematics::DistanceToSegment(point, GroundPoint(other.Waypoint), GroundPoint(other.NextWaypoint)) <= clearance)
        return false;
    const Mathematics::Vector3 from = grid.CellCenter(other.CellX, other.CellZ);
    const Mathematics::Vector3 through = grid.CellCenter(self.CellX, self.CellZ);
    const float32 length = Mathematics::GroundDistance(from, through);
    if (length <= kSamePointMeters)
        return true;
    const float32 reach = (length + static_cast<float32>(kMakeWayRings) * cellSize) / length;
    Mathematics::Vector3 beyond = from;
    beyond.x += (through.x - from.x) * reach;
    beyond.z += (through.z - from.z) * reach;
    return Mathematics::DistanceToSegment(point, GroundPoint(from), GroundPoint(beyond)) > clearance;
}

bool Picked(std::span<const PickedCell> picked, uint32 mapIndex, uint32 cell)
{
    return std::any_of(picked.begin(), picked.end(),
                       [&](const PickedCell& pickedCell) { return pickedCell.MapIndex == mapIndex && pickedCell.Cell == cell; });
}

// True when the footprint of a body of `self` at the cell holds no wall and no other body.
bool FootprintFree(const Pathfinding::GridMap& grid, uint32 cellX, uint32 cellZ, const Record& self, float32 currentTime)
{
    const int32 footprint = static_cast<int32>(grid.FootprintRadiusInCells(self.Radius));
    for (int32 dz = -footprint; dz <= footprint; ++dz)
    {
        for (int32 dx = -footprint; dx <= footprint; ++dx)
        {
            const int32 footprintX = static_cast<int32>(cellX) + dx;
            const int32 footprintZ = static_cast<int32>(cellZ) + dz;
            if (footprintX < 0 || footprintZ < 0 ||
                !grid.IsValidCell(static_cast<uint32>(footprintX), static_cast<uint32>(footprintZ)) ||
                grid.IsCellBlocked(static_cast<uint32>(footprintX), static_cast<uint32>(footprintZ)) ||
                grid.IsOccupiedByOther(static_cast<uint32>(footprintX), static_cast<uint32>(footprintZ), self.Id, currentTime))
                return false;
        }
    }
    return true;
}

// True when the straight move from `start` to `end` enters no cell that holds another body, sampled at
// a quarter of a cell. Walls are IsSegmentClear's test.
bool MoveClearOfBodies(const Pathfinding::GridMap& grid, const Mathematics::Vector3& start, const Mathematics::Vector3& end,
                       const Record& self, float32 currentTime)
{
    const float32 length = Mathematics::GroundDistance(start, end);
    const int32 samples = static_cast<int32>(std::ceil(length / (kBodySampleCells * grid.GetSettings().CellSize)));
    for (int32 i = 1; i <= samples; ++i)
    {
        const float32 fraction = static_cast<float32>(i) / static_cast<float32>(samples);
        Mathematics::Vector3 point = start;
        point.x += (end.x - start.x) * fraction;
        point.z += (end.z - start.z) * fraction;
        uint32 cellX = 0;
        uint32 cellZ = 0;
        if (grid.LocalToCell(point, cellX, cellZ) && grid.IsOccupiedByOther(cellX, cellZ, self.Id, currentTime))
            return false;
    }
    return true;
}

// The nearest cell, in rings 1 to kMakeWayRings round `self`'s cell, that `self` can walk to straight
// from its cell's center and stand in off `other`'s route; the first in scan order on equal distances.
// False when none. StepAside walks that same line: first to the center, then to the cell.
bool FindAsideCell(const Pathfinding::GridMap& grid, const Record& self, const Record& other,
                   std::span<const PickedCell> picked, float32 currentTime, uint32& outCell, float32& outDistance)
{
    const Mathematics::Vector3 start = grid.CellCenter(self.CellX, self.CellZ);
    const float32 sweepRadius = grid.GetSettings().Type == Pathfinding::GridType::Square ? self.Radius : 0.0f;
    bool found = false;
    for (int32 ring = 1; ring <= kMakeWayRings && !found; ++ring)
    {
        for (int32 dz = -ring; dz <= ring; ++dz)
        {
            for (int32 dx = -ring; dx <= ring; ++dx)
            {
                if (std::max(std::abs(dx), std::abs(dz)) != ring)
                    continue;
                const int32 ringX = static_cast<int32>(self.CellX) + dx;
                const int32 ringZ = static_cast<int32>(self.CellZ) + dz;
                if (ringX < 0 || ringZ < 0 || !grid.IsValidCell(static_cast<uint32>(ringX), static_cast<uint32>(ringZ)))
                    continue;
                const uint32 cellX = static_cast<uint32>(ringX);
                const uint32 cellZ = static_cast<uint32>(ringZ);
                const Mathematics::Vector3 center = grid.CellCenter(cellX, cellZ);
                const float32 distance = Mathematics::GroundDistance(start, center);
                if ((found && distance >= outDistance) || Picked(picked, self.MapIndex, grid.CellIndex(cellX, cellZ)) ||
                    !FootprintFree(grid, cellX, cellZ, self, currentTime) || !OffRoute(grid, center, self, other) ||
                    !grid.IsSegmentClear(start, center, sweepRadius) || !MoveClearOfBodies(grid, start, center, self, currentTime))
                    continue;
                found = true;
                outDistance = distance;
                outCell = grid.CellIndex(cellX, cellZ);
            }
        }
    }
    return found;
}

// The route of `passer` in offsets from its grid's origin: where it stands, then its path from its current
// point on, read from the path buffer for at most kBackOutCells cells of length. Its two waypoints when it
// has no path. OffRoute sees only the next two waypoints, which a corridor with bends outruns.
void ReadRoute(const Pathfinding::GridMap& grid, const Pathfinding::PathBuffer& paths, const Record& passer,
               std::pmr::vector<Mathematics::Vector3>& route)
{
    route.clear();
    route.push_back(passer.Position);
    const uint32 count = paths.GetPointCount(passer.Path);
    if (passer.PathPoint >= count)
    {
        route.push_back(passer.Waypoint);
        route.push_back(passer.NextWaypoint);
        return;
    }
    const float32 reach = static_cast<float32>(kBackOutCells) * grid.GetSettings().CellSize;
    float32 length = 0.0f;
    for (uint32 point = passer.PathPoint; point < count && length <= reach; ++point)
    {
        route.push_back(grid.GetSettings().ToLocal(paths.GetPoint(passer.Path, point)));
        length += Mathematics::GroundDistance(route[route.size() - 2], route.back());
    }
}

// True when a body at `center` keeps `clearance` from every segment of `route`.
bool OffPath(const Mathematics::Vector3& center, std::span<const Mathematics::Vector3> route, float32 clearance)
{
    const Mathematics::Vector2 point = Mathematics::GroundPoint(center);
    for (std::size_t k = 0; k + 1 < route.size(); ++k)
        if (Mathematics::DistanceToSegment(point, Mathematics::GroundPoint(route[k]), Mathematics::GroundPoint(route[k + 1])) <=
            clearance)
            return false;
    return true;
}

// The last cell before the end of the walk that ends at nodes[end] that the footprint of `passer` covers on
// `route`: the passer goes through it, and then the walker stands clear (StandsInViaCell). `fallback` when none.
uint32 LastOnRouteCell(const Pathfinding::GridMap& grid, std::span<const WalkNode> nodes, std::size_t end,
                       std::span<const Mathematics::Vector3> route, const Record& passer, uint32 fallback)
{
    const float32 cover =
        (0.5f + static_cast<float32>(grid.FootprintRadiusInCells(passer.Radius))) * grid.GetSettings().CellSize;
    for (std::size_t step = nodes[end].From;; step = nodes[step].From)
    {
        uint32 cellX = 0;
        uint32 cellZ = 0;
        grid.CellFromIndex(nodes[step].Cell, cellX, cellZ);
        if (!OffPath(grid.CellCenter(cellX, cellZ), route, cover))
            return nodes[step].Cell;
        if (step == 0)
            return fallback;
    }
}

Record* FindRecord(std::span<Record> records, uint32 id)
{
    const auto it = std::lower_bound(records.begin(), records.end(), id,
                                     [](const Record& record, uint32 value) { return record.Id < value; });
    return it != records.end() && it->Id == id ? &*it : nullptr;
}

// The agent whose body is in the cell at `currentTime`, other than `selfId`; 0 when none.
uint32 BodyIn(const Pathfinding::GridMap& grid, uint32 cellX, uint32 cellZ, uint32 selfId, float32 currentTime)
{
    const Pathfinding::CellReservation reservation = grid.GetCellReservation(cellX, cellZ);
    return reservation.Occupancy != 0 && reservation.IsActive(currentTime) && reservation.AgentId != selfId
               ? reservation.AgentId
               : 0;
}

// True when a walk that makes way for `passer` may go through the body of `body`: it walks, it is not the
// passer, and it does not make way, or it makes way for the same passer and has not reached its cell. The
// movement does not move a body with no destination, so such a body is never pushed.
bool Pushable(const Record* body, const Record& passer, const Pathfinding::GridMap& grid)
{
    if (!body || !body->Walking || body->Id == passer.Id || body->MapIndex != passer.MapIndex ||
        body->MapGeneration != passer.MapGeneration)
        return false;
    const bool decided = body->Choice == Decision::MakeWay;
    const uint32 makeWayFor = decided ? body->NewMakeWayFor : body->MakeWayFor;
    const uint32 aside = decided ? body->NewMakeWayCell : body->MakeWayCell;
    return makeWayFor == 0 || (makeWayFor == passer.Id && grid.CellIndex(body->CellX, body->CellZ) != aside);
}

// True when `self` may walk into the cell as it backs out from `passer`: its footprint holds no wall and only
// bodies it may push, it stays clear of the passer's footprint, and the cell is not the passer's destination,
// where the passer would stand and shut it in.
bool CanBackInto(const Pathfinding::GridMap& grid, uint32 cellX, uint32 cellZ, const Record& self, const Record& passer,
                 std::span<Record> records, float32 currentTime)
{
    const int32 footprint = static_cast<int32>(grid.FootprintRadiusInCells(self.Radius));
    const int32 reach = footprint + static_cast<int32>(grid.FootprintRadiusInCells(passer.Radius));
    if (std::abs(static_cast<int32>(cellX) - static_cast<int32>(passer.CellX)) <= reach &&
        std::abs(static_cast<int32>(cellZ) - static_cast<int32>(passer.CellZ)) <= reach)
        return false;
    uint32 goalX = 0;
    uint32 goalZ = 0;
    if (passer.Walking && grid.LocalToCell(passer.Destination, goalX, goalZ) && goalX == cellX && goalZ == cellZ)
        return false;
    for (int32 dz = -footprint; dz <= footprint; ++dz)
    {
        for (int32 dx = -footprint; dx <= footprint; ++dx)
        {
            const int32 footprintX = static_cast<int32>(cellX) + dx;
            const int32 footprintZ = static_cast<int32>(cellZ) + dz;
            if (footprintX < 0 || footprintZ < 0 ||
                !grid.IsValidCell(static_cast<uint32>(footprintX), static_cast<uint32>(footprintZ)) ||
                grid.IsCellBlocked(static_cast<uint32>(footprintX), static_cast<uint32>(footprintZ)))
                return false;
            const uint32 body = BodyIn(grid, static_cast<uint32>(footprintX), static_cast<uint32>(footprintZ), self.Id, currentTime);
            if (body != 0 && !Pushable(FindRecord(records, body), passer, grid))
                return false;
        }
    }
    return true;
}

// Breadth-first on the solver's graph from cell `start` over the cells that `self` can back into from `passer`
// and that no other agent picked, at most kBackOutCells expanded: to `goal`, or else to the nearest cell off
// `route` whose footprint holds no other body. Returns the end's index in `nodes`, or kNoNode.
std::size_t SearchWalk(const Pathfinding::GridMap& grid, const Record& self, const Record& passer, uint32 start,
                       std::optional<uint32> goal, std::span<const Mathematics::Vector3> route,
                       std::span<const PickedCell> picked, std::span<Record> records, float32 currentTime,
                       std::pmr::vector<WalkNode>& nodes, std::span<uint64> visited)
{
    nodes.clear();
    nodes.push_back({start, 0, 0});
    std::fill(visited.begin(), visited.end(), uint64{0});
    uint32 startX = 0;
    uint32 startZ = 0;
    grid.CellFromIndex(start, startX, startZ);
    MarkVisited(visited, startX, startZ, startX, startZ);
    const uint32 selfReach = grid.FootprintRadiusInCells(self.Radius);
    const float32 clearance = (0.5f + static_cast<float32>(selfReach)) * grid.GetSettings().CellSize + passer.Radius;
    for (std::size_t next = 0; next < nodes.size() && next < kBackOutCells; ++next)
    {
        uint32 cells[8];
        float32 costs[8];
        const uint32 count = grid.GetWalkableNeighbors(nodes[next].Cell, selfReach, cells, costs);
        for (uint32 slot = 0; slot < count; ++slot)
        {
            const uint32 cell = cells[slot];
            const bool isGoal = goal && cell == *goal;
            if (!isGoal && Picked(picked, self.MapIndex, cell))
                continue;
            uint32 cellX = 0;
            uint32 cellZ = 0;
            grid.CellFromIndex(cell, cellX, cellZ);
            // A cell refused once is refused again: what refuses it does not depend on the node it is reached from.
            if (!MarkVisited(visited, startX, startZ, cellX, cellZ) ||
                !CanBackInto(grid, cellX, cellZ, self, passer, records, currentTime))
                continue;
            nodes.push_back({cell, static_cast<uint32>(next), nodes[next].Steps + 1});
            const bool end = goal ? isGoal
                                  : FootprintFree(grid, cellX, cellZ, self, currentTime) &&
                                        OffPath(grid.CellCenter(cellX, cellZ), route, clearance);
            if (end)
                return nodes.size() - 1;
        }
    }
    return kNoNode;
}

// A back-out holds 2 s and twice its walk's time: the agent walks back out, then the other agent comes through.
float32 BackOutUntil(const Pathfinding::GridMap& grid, const Record& self, uint32 steps, float32 currentTime)
{
    const float32 walkSeconds = self.Speed > 0.0f ? static_cast<float32>(steps) * grid.GetSettings().CellSize / self.Speed : 0.0f;
    return currentTime + kMakeWayHoldSeconds + 2.0f * walkSeconds;
}

// The bodies on the walk that ends at nodes[end] that do not make way yet, each once, with the steps to the
// first cell of the walk that holds it; the rear (the most steps) first, equal steps in AgentId order.
void BodiesOnWalk(const Pathfinding::GridMap& grid, std::span<Record> records, const Record& self,
                  std::span<const WalkNode> nodes, std::size_t end, float32 currentTime, std::pmr::vector<Push>& pushes)
{
    pushes.clear();
    const int32 footprint = static_cast<int32>(grid.FootprintRadiusInCells(self.Radius));
    for (std::size_t step = end; step != 0; step = nodes[step].From)
    {
        uint32 cellX = 0;
        uint32 cellZ = 0;
        grid.CellFromIndex(nodes[step].Cell, cellX, cellZ);
        for (int32 dz = -footprint; dz <= footprint; ++dz)
        {
            for (int32 dx = -footprint; dx <= footprint; ++dx)
            {
                const uint32 footprintX = static_cast<uint32>(static_cast<int32>(cellX) + dx);
                const uint32 footprintZ = static_cast<uint32>(static_cast<int32>(cellZ) + dz);
                Record* body = FindRecord(records, BodyIn(grid, footprintX, footprintZ, self.Id, currentTime));
                if (!body || body->MakeWayFor != 0 || body->Choice == Decision::MakeWay)
                    continue;
                const auto it = std::find_if(pushes.begin(), pushes.end(), [body](const Push& push) { return push.Body == body; });
                if (it == pushes.end())
                    pushes.push_back({body, nodes[step].Steps});
                else
                    it->Steps = nodes[step].Steps;
            }
        }
    }
    std::sort(pushes.begin(), pushes.end(), [](const Push& first, const Push& second)
              { return first.Steps != second.Steps ? first.Steps > second.Steps : first.Body->Id < second.Body->Id; });
}

// The capacity check: each body in `lists.Trial`, from the rear, gets a walk of its own from its cell to a
// free cell off `route` that no other agent picked; each cell found is picked. False when one body has none. A body
// whose walk is off the route from its own cell on takes `via`, the yielder's via cell.
bool FindPushCells(const Pathfinding::GridMap& grid, std::span<Record> records, const Record& passer, uint32 via,
                   std::pmr::vector<PickedCell>& picked, BackOutLists& lists, float32 currentTime)
{
    for (Push& push : lists.Trial)
    {
        const Record& body = *push.Body;
        const std::size_t end = SearchWalk(grid, body, passer, grid.CellIndex(body.CellX, body.CellZ), std::nullopt,
                                           lists.Route, picked, records, currentTime, lists.PushWalk, lists.Visited);
        if (end == kNoNode)
            return false;
        push.Cell = lists.PushWalk[end].Cell;
        push.Via = LastOnRouteCell(grid, lists.PushWalk, end, lists.Route, passer, via);
        push.Until = BackOutUntil(grid, body, lists.PushWalk[end].Steps, currentTime);
        picked.push_back({body.MapIndex, push.Cell});
    }
    return true;
}

// Decides that `body` makes way for `passer` along its walk, from its own cell's center, in the same pass.
void MakeWayAlong(Record& body, const Record& passer, const Pathfinding::GridMap& grid, uint32 via, uint32 cell,
                  float32 until, std::pmr::vector<PickedCell>& picked)
{
    body.Choice = Decision::MakeWay;
    body.NewMakeWayFor = passer.Id;
    body.NewMakeWayVia = via;
    body.NewMakeWayCell = cell;
    body.NewMakeWayLeg = grid.CellIndex(body.CellX, body.CellZ);
    body.NewMakeWayUntil = until;
    body.NewMakeWayStage = Components::NavigationMakeWayStage::ToWalkStart;
    picked.push_back({body.MapIndex, cell});
}

// The agent that blocks `record` this step, on the same map; null when it is not refused or not known.
Record* Blocker(std::span<Record> records, const Record& record)
{
    if (record.BlockedBy == 0)
        return nullptr;
    Record* blocker = FindRecord(records, record.BlockedBy);
    if (!blocker || blocker->MapIndex != record.MapIndex || blocker->MapGeneration != record.MapGeneration)
        return nullptr;
    return blocker;
}

Record TakeRecord(const Components::NavigationAgent& agent, const Components::NavigationAgentState& state,
                  const Pathfinding::GridMap& grid)
{
    const Pathfinding::GridSettings& settings = grid.GetSettings();
    Record record;
    record.Id = agent.AgentId;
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

// Ends the make-way of `yielder` once the agent it made way for has gone through the yielder's via cell (it
// stood in that cell and stands in it no more), has no destination, is gone, or at MakeWayUntil. Where
// that agent's destination lies says nothing: a route can turn back past the aside cell.
void DecideGoBack(std::span<Record> records, Record& yielder, const Pathfinding::GridMap& grid,
                  std::pmr::vector<PickedCell>& picked, float32 currentTime)
{
    using Components::NavigationMakeWayStage;
    const Record* passer = FindRecord(records, yielder.MakeWayFor);
    bool passed = !passer || !passer->Walking || currentTime >= yielder.MakeWayUntil;
    if (!passed)
    {
        const bool inViaCell = StandsInViaCell(grid, yielder, *passer);
        passed = yielder.MakeWayStage == NavigationMakeWayStage::PasserInViaCell && !inViaCell;
        if (inViaCell)
            yielder.MakeWayStage = NavigationMakeWayStage::PasserInViaCell;
    }
    if (passed)
        yielder.Choice = Decision::GoBack;
    else
        picked.push_back({yielder.MapIndex, yielder.MakeWayCell});
}

// Moves a back-out on to its next leg once the agent stands on its leg cell's center: the first cell of the
// shortest walk on the solver's graph from there to MakeWayCell. One search for each cell walked, not each
// step. The make-way ends when no walk is left.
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
                                                records, currentTime, lists.Walk, lists.Visited)
                                   : kNoNode;
    if (end == kNoNode)
    {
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
// A tie goes to the higher AgentId; with no walk, all members solve again.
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
                       lists.Visited);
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
        MakeWayAlong(*push.Body, *yieldFor, *grid, push.Via, push.Cell, push.Until, picked);
}

// Pushes the body that refused a leg of `yielder` (BlockedBy) for the same passer, along a walk of its own to a
// free cell off the passer's route. The search takes the body's retry period, as a solve does.
void PushRefuser(std::span<Record> records, const Record& yielder, Pathfinding::NavigationWorld& navWorld,
                 std::pmr::vector<PickedCell>& picked, BackOutLists& lists, float32 currentTime)
{
    if (yielder.Choice == Decision::GoBack || yielder.BlockedBy == 0)
        return;
    Record* body = FindRecord(records, yielder.BlockedBy);
    const Record* passer = FindRecord(records, yielder.MakeWayFor);
    const auto* grid = navWorld.GetGridMap({yielder.MapIndex, yielder.MapGeneration});
    if (!grid || !passer || !body || body->MakeWayFor != 0 || body->Choice != Decision::None ||
        !Pushable(body, *passer, *grid) || currentTime < body->BlockedRetryTime)
        return;
    body->Searched = true;
    ReadRoute(*grid, navWorld.GetPathBuffer(), *passer, lists.Route);
    const std::size_t end = SearchWalk(*grid, *body, *passer, grid->CellIndex(body->CellX, body->CellZ), std::nullopt,
                                       lists.Route, picked, records, currentTime, lists.Walk, lists.Visited);
    if (end == kNoNode)
        return;
    MakeWayAlong(*body, *passer, *grid, LastOnRouteCell(*grid, lists.Walk, end, lists.Route, *passer, yielder.MakeWayVia),
                 lists.Walk[end].Cell, BackOutUntil(*grid, *body, lists.Walk[end].Steps, currentTime), picked);
}

// The choice of an agent on a chain that ends at `head`: it waits while the head makes way, stands aside
// or waits itself, so a file behind an agent that makes way keeps its path. Else it solves again.
Decision ChainChoice(const Record* head)
{
    if (!head)
        return Decision::SolveAgain;
    if (head->Choice == Decision::MakeWay || head->Choice == Decision::Wait ||
        (head->Choice == Decision::None && head->MakeWayFor != 0))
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
    return !head->Walking && head->MakeWayFor == 0;
}

// Walks each refused agent's chain of blockers in AgentId order; a walk that meets itself closes a cycle.
// An agent that makes way ends a chain and is never a cycle member: its make-way holds. Its lists take
// their memory from `memory`.
void DecideRefused(std::span<Record> records, Pathfinding::NavigationWorld& navWorld,
                   std::pmr::vector<PickedCell>& picked, BackOutLists& lists, std::pmr::memory_resource& memory,
                   float32 currentTime)
{
    std::pmr::vector<Record*> walk{&memory};
    std::pmr::vector<Record*> cycle{&memory};
    for (std::size_t start = 0; start < records.size(); ++start)
    {
        if (records[start].BlockedBy == 0 || records[start].MakeWayFor != 0 || records[start].Walk != 0)
            continue;
        const uint32 walkId = static_cast<uint32>(start) + 1;
        walk.clear();
        Record* node = &records[start];
        while (node && node->BlockedBy != 0 && node->MakeWayFor == 0 && node->Walk == 0 && node->Choice == Decision::None)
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
        while (node && node->BlockedBy != 0 && node->MakeWayFor == 0 && node->Choice == Decision::None)
        {
            chain.push_back(node);
            node = Blocker(records, *node);
        }
        const Decision choice = ChainChoice(node);
        const bool stays = ChainStays(node);
        const bool headStands = choice == Decision::SolveAgain && node && !node->Walking;
        for (Record* member : chain)
        {
            member->Choice = choice;
            member->Stays = stays;
            member->FirstRefusalByStandingBody = headStands && member->BlockedBy != member->LastBlockedBy;
        }
    }
}

// An agent refused by the holder of its destination cell waits while that holder makes way, and one retry
// period more: a back-out can hold longer than kDestinationHolderRetries periods. A holder that goes back sets none.
void ExtendDestinationWaits(std::span<Record> records)
{
    for (Record& record : records)
    {
        if (record.BlockedBy == 0 || record.BlockedBy != record.DestinationHolder)
            continue;
        const Record* holder = FindRecord(records, record.BlockedBy);
        if (!holder || holder->Choice == Decision::GoBack)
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
    switch (record.Choice)
    {
    case Decision::MakeWay:
        state.MakeWayFor = record.NewMakeWayFor;
        state.MakeWayVia = record.NewMakeWayVia;
        state.MakeWayCell = record.NewMakeWayCell;
        state.MakeWayLeg = record.NewMakeWayLeg;
        state.MakeWayUntil = record.NewMakeWayUntil;
        state.MakeWayStage = record.NewMakeWayStage;
        break;
    case Decision::GoBack:
        state.MakeWayFor = 0;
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
    const std::optional<Mathematics::Vector3> wayOut = WayOutOfCell(*grid, record);
    if (!wayOut)
        return 0;
    using Mathematics::GroundPoint;
    const Mathematics::Vector2 center = GroundPoint(grid->CellCenter(record.CellX, record.CellZ));
    const Mathematics::Vector2 blockerAt = GroundPoint(blocker->Position);
    if (Mathematics::Vector2::Dot(blockerAt - center, GroundPoint(*wayOut) - center) <= 0.0f)
        return 0;
    const float32 distance = Mathematics::DistanceToSegment(blockerAt, center, GroundPoint(*wayOut));
    if (distance >= record.Radius + blocker->Radius)
        return 0;
    return SegmentEntersBodyCells(*grid, grid->CellCenter(record.CellX, record.CellZ), *wayOut, *blocker) ? blocker->Id
                                                                                                          : 0;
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
        state.DestinationWaitUntil = currentTime + static_cast<float32>(kDestinationHolderRetries) * kBlockedRetrySeconds;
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

void StepAside(const Components::NavigationAgent& agent, Components::NavigationAgentState& state,
               Pathfinding::NavigationWorld& navWorld, float32 deltaTime, float32 currentTime)
{
    state.Velocity = {};
    auto* grid = navWorld.GetGridMap({state.NavMapIndex, state.NavMapGeneration});
    if (!grid)
    {
        state.MakeWayFor = 0;
        state.PathDirty = true;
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
        state.MakeWayFor = 0;
        state.PathDirty = true;
        StampNavigationAgentOccupancy(agent, state, state.StepPosition, currentTime);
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
        StampNavigationAgentOccupancy(agent, state, state.StepPosition, currentTime);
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
        if (sameCell || !grid->IsOccupiedByOther(nextX, nextZ, agent.AgentId, currentTime))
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
    StampNavigationAgentOccupancy(agent, state, state.StepPosition, currentTime);
}

namespace
{

// A new hold takes its first step toward the cell's center in the step of the refusal, so the agent does not stand
// that step at the edge where it was refused. The step stays in the agent's own cell, so its stamp holds the same
// cells.
void StepBackIntoHold(const Components::NavigationAgent& agent, Components::NavigationAgentState& state,
                      const Record& record, Pathfinding::NavigationWorld& navWorld, float32 deltaTime, float32 currentTime)
{
    const auto* grid = navWorld.GetGridMap({record.MapIndex, record.MapGeneration});
    if (!grid)
        return;
    StepToOwnCellCenter(agent, state, grid->GetSettings().ToWorld(grid->CellCenter(record.CellX, record.CellZ)), deltaTime);
    state.Velocity = {};
    StampNavigationAgentOccupancy(agent, state, state.StepPosition, currentTime);
}

// Writes the pass's decision for one agent into its state, and its hold (WaitFor) with a new hold's first step. An
// agent with no record (not on a grid) keeps no refusal and no hold.
void ApplyRecordAndHold(const Components::NavigationAgent& agent, Components::NavigationAgentState& state,
                        std::span<Record> records, Pathfinding::NavigationWorld& navWorld, float32 deltaTime,
                        float32 currentTime)
{
    if (const Record* record = FindRecord(records, agent.AgentId))
    {
        Apply(*record, state, currentTime);
        const bool held = state.WaitFor != 0;
        state.WaitFor = HoldFor(records, *record, navWorld);
        if (state.WaitFor != 0 && !held)
            StepBackIntoHold(agent, state, *record, navWorld, deltaTime, currentTime);
    }
    else
    {
        state.BlockedBy = state.LastBlockedBy = 0;
        state.WaitFor = 0;
    }
}

} // namespace

void ResolveRefusals(ECS::World& world, Pathfinding::NavigationWorld& navWorld, float32 deltaTime, float32 currentTime)
{
    Memory::ScratchScope scratch;
    std::pmr::vector<Record> records{&scratch.Resource()};
    world.Query<ECS::Read<Components::NavigationAgent>, ECS::Read<Components::NavigationAgentState>>().Each(
        [&](ECS::EntityHandle, const Components::NavigationAgent& agent, const Components::NavigationAgentState& state)
        {
            if (agent.AgentId == 0)
                return;
            if (const auto* grid = navWorld.GetGridMap({state.NavMapIndex, state.NavMapGeneration}))
                records.push_back(TakeRecord(agent, state, *grid));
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
    DecideRefused(records, navWorld, picked, lists, scratch.Resource(), currentTime);
    ExtendDestinationWaits(records);

    world.Query<ECS::Read<Components::NavigationAgent>, ECS::Write<Components::NavigationAgentState>>().Each(
        [&](ECS::EntityHandle, const Components::NavigationAgent& agent, Components::NavigationAgentState& state)
        { ApplyRecordAndHold(agent, state, records, navWorld, deltaTime, currentTime); });
}

} // namespace GameEngine::PathfindingECS
