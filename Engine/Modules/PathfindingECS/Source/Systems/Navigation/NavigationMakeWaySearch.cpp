#include "Systems/Navigation/NavigationMakeWaySearch.h"

#include "Mathematics/Geometry.h"
#include "Pathfinding/GridMap.h"
#include "Pathfinding/PathBuffer.h"

#include <algorithm>
#include <cassert>
#include <cmath>

namespace GameEngine::PathfindingECS::MakeWay
{

namespace
{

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

// The agent whose body is in the cell at `currentTime`, other than `selfId`; 0 when none.
uint32 BodyIn(const Pathfinding::GridMap& grid, uint32 cellX, uint32 cellZ, uint32 selfId, float32 currentTime)
{
    const Pathfinding::CellReservation reservation = grid.GetCellReservation(cellX, cellZ);
    return reservation.Occupancy != 0 && reservation.IsActive(currentTime) && reservation.AgentId != selfId
               ? reservation.AgentId
               : 0;
}

// True when the cell is the goal of `passer` (PasserGoalCell).
bool IsPasserGoal(const Pathfinding::GridMap& grid, const Record& passer, uint32 cellX, uint32 cellZ)
{
    uint32 goalX = 0;
    uint32 goalZ = 0;
    return PasserGoalCell(grid, passer, goalX, goalZ) && goalX == cellX && goalZ == cellZ;
}

// True when `self` may walk into the cell as it backs out from `passer`: its footprint holds no wall and only
// bodies it may push, and stays clear of the passer's footprint unless PassThrough. A walker with no order never
// enters the passer's goal, where the passer then stands. With no passer, only walls refuse the cell.
bool CanBackInto(const Pathfinding::GridMap& grid, uint32 cellX, uint32 cellZ, const Record& self, const Record* passer,
                 PasserCells passerCells, std::span<Record> records, float32 currentTime)
{
    const int32 footprint = static_cast<int32>(grid.FootprintRadiusInCells(self.Radius));
    if (passer && passerCells == PasserCells::Refused)
    {
        const int32 reach = footprint + static_cast<int32>(grid.FootprintRadiusInCells(passer->Radius));
        if (std::abs(static_cast<int32>(cellX) - static_cast<int32>(passer->CellX)) <= reach &&
            std::abs(static_cast<int32>(cellZ) - static_cast<int32>(passer->CellZ)) <= reach)
            return false;
    }
    if (passer && !self.Walking && IsPasserGoal(grid, *passer, cellX, cellZ))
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
            if (!passer)
                continue;
            const uint32 body = BodyIn(grid, static_cast<uint32>(footprintX), static_cast<uint32>(footprintZ), self.Id, currentTime);
            const bool passerBody = passerCells == PasserCells::PassThrough && body == passer->Id;
            if (body != 0 && !passerBody && !Pushable(FindRecord(records, body), *passer, grid, !self.Walking))
                return false;
        }
    }
    return true;
}

// The cells from (cellX, cellZ) to (homeX, homeZ) on the larger axis: the fewest steps of a walk with no wall.
uint32 CellsBetween(uint32 cellX, uint32 cellZ, uint32 homeX, uint32 homeZ)
{
    return static_cast<uint32>(std::max(std::abs(static_cast<int64>(cellX) - homeX), std::abs(static_cast<int64>(cellZ) - homeZ)));
}

// The heap order of a walk home: the smallest estimate first; of equal estimates, the node with more steps, so the
// search takes a straight way first.
bool ExpandsLater(const OpenNode& first, const OpenNode& second)
{
    return first.Estimate != second.Estimate ? first.Estimate > second.Estimate : first.Steps < second.Steps;
}

} // namespace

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

bool Pushable(const Record* body, const Record& passer, const Pathfinding::GridMap& grid, bool pushesStanding)
{
    if (!body || body->NoCells || body->Id == passer.Id || body->MapIndex != passer.MapIndex ||
        body->MapGeneration != passer.MapGeneration)
        return false;
    if (!body->Walking && (!pushesStanding || body->HoldPlace || WalksHome(*body)))
        return false;
    const bool decided = body->Choice == Decision::MakeWay;
    const uint32 makeWayFor = decided ? body->NewMakeWayFor : body->MakeWayFor;
    const uint32 aside = decided ? body->NewMakeWayCell : body->MakeWayCell;
    return makeWayFor == 0 || (makeWayFor == passer.Id && grid.CellIndex(body->CellX, body->CellZ) != aside);
}

bool PasserGoalCell(const Pathfinding::GridMap& grid, const Record& passer, uint32& cellX, uint32& cellZ)
{
    if (passer.Walking)
        return grid.LocalToCell(passer.Destination, cellX, cellZ);
    if (!WalksHome(passer))
        return false;
    grid.CellFromIndex(passer.MakeWayHome, cellX, cellZ);
    return true;
}

std::size_t SearchWalk(const Pathfinding::GridMap& grid, const Record& self, const Record& passer, uint32 start,
                       std::optional<uint32> goal, std::span<const Mathematics::Vector3> route,
                       std::span<const PickedCell> picked, std::span<Record> records, float32 currentTime,
                       std::pmr::vector<WalkNode>& nodes, std::span<uint64> visited, PasserCells passerCells)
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
                !CanBackInto(grid, cellX, cellZ, self, &passer, passerCells, records, currentTime))
                continue;
            nodes.push_back({cell, static_cast<uint32>(next), nodes[next].Steps + 1});
            const bool end = goal ? isGoal
                                  : FootprintFree(grid, cellX, cellZ, self, currentTime) &&
                                        OffPath(grid.CellCenter(cellX, cellZ), route, clearance) &&
                                        !IsPasserGoal(grid, passer, cellX, cellZ);
            if (end)
                return nodes.size() - 1;
        }
    }
    return kNoNode;
}

std::size_t SearchHomeWalk(const Pathfinding::GridMap& grid, const Record& self, uint32 start, uint32 home,
                           BackOutLists& lists)
{
    std::pmr::vector<WalkNode>& nodes = lists.Walk;
    std::pmr::vector<OpenNode>& open = lists.Open;
    nodes.clear();
    open.clear();
    std::fill(lists.Visited.begin(), lists.Visited.end(), uint64{0});
    uint32 startX = 0;
    uint32 startZ = 0;
    grid.CellFromIndex(start, startX, startZ);
    uint32 homeX = 0;
    uint32 homeZ = 0;
    grid.CellFromIndex(home, homeX, homeZ);
    nodes.push_back({start, 0, 0});
    open.push_back({CellsBetween(startX, startZ, homeX, homeZ), 0, 0});
    MarkVisited(lists.Visited, startX, startZ, startX, startZ);
    const uint32 selfReach = grid.FootprintRadiusInCells(self.Radius);
    for (std::size_t expanded = 0; !open.empty() && expanded < kHomeWalkCells; ++expanded)
    {
        std::pop_heap(open.begin(), open.end(), ExpandsLater);
        const OpenNode next = open.back();
        open.pop_back();
        if (nodes[next.Node].Cell == home)
            return next.Node;
        uint32 cells[8];
        float32 costs[8];
        const uint32 count = grid.GetWalkableNeighbors(nodes[next.Node].Cell, selfReach, cells, costs);
        for (uint32 slot = 0; slot < count; ++slot)
        {
            uint32 cellX = 0;
            uint32 cellZ = 0;
            grid.CellFromIndex(cells[slot], cellX, cellZ);
            if (std::abs(static_cast<int64>(cellX) - startX) > static_cast<int64>(kBackOutCells) ||
                std::abs(static_cast<int64>(cellZ) - startZ) > static_cast<int64>(kBackOutCells) ||
                !MarkVisited(lists.Visited, startX, startZ, cellX, cellZ) ||
                !CanBackInto(grid, cellX, cellZ, self, nullptr, PasserCells::Refused, {}, 0.0f))
                continue;
            const uint32 steps = nodes[next.Node].Steps + 1;
            nodes.push_back({cells[slot], next.Node, steps});
            open.push_back({steps + CellsBetween(cellX, cellZ, homeX, homeZ), steps, static_cast<uint32>(nodes.size() - 1)});
            std::push_heap(open.begin(), open.end(), ExpandsLater);
        }
    }
    return kNoNode;
}

float32 BackOutUntil(const Pathfinding::GridMap& grid, const Record& self, uint32 steps, float32 currentTime)
{
    const float32 walkSeconds = self.Speed > 0.0f ? static_cast<float32>(steps) * grid.GetSettings().CellSize / self.Speed : 0.0f;
    return MakeWayUntil(walkSeconds, currentTime);
}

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

bool FindPushCells(const Pathfinding::GridMap& grid, std::span<Record> records, const Record& passer, uint32 via,
                   std::pmr::vector<PickedCell>& picked, BackOutLists& lists, float32 currentTime)
{
    for (Push& push : lists.Trial)
    {
        const Record& body = *push.Body;
        const std::size_t end = SearchWalk(grid, body, passer, grid.CellIndex(body.CellX, body.CellZ), std::nullopt,
                                           lists.Route, picked, records, currentTime, lists.PushWalk, lists.Visited,
                                           PasserCells::Refused);
        if (end == kNoNode)
            return false;
        push.Cell = lists.PushWalk[end].Cell;
        push.Via = LastOnRouteCell(grid, lists.PushWalk, end, lists.Route, passer, via);
        push.Until = BackOutUntil(grid, body, lists.PushWalk[end].Steps, currentTime);
        picked.push_back({body.MapIndex, push.Cell});
    }
    return true;
}

void MakeWayAlong(Record& body, const Record& passer, const Pathfinding::GridMap& grid, uint32 via, uint32 cell,
                  float32 until, std::pmr::vector<PickedCell>& picked, uint8 depth)
{
    body.Choice = Decision::MakeWay;
    body.NewMakeWayFor = passer.Id;
    body.NewMakeWayVia = via;
    body.NewMakeWayCell = cell;
    body.NewMakeWayLeg = grid.CellIndex(body.CellX, body.CellZ);
    body.NewMakeWayUntil = until;
    body.NewMakeWayStage = Components::NavigationMakeWayStage::ToWalkStart;
    SetStandingHome(body, grid, depth);
    picked.push_back({body.MapIndex, cell});
}

void SetStandingHome(Record& body, const Pathfinding::GridMap& grid, uint8 depth)
{
    if (body.Walking)
    {
        body.NewMakeWayDepth = 0;
        return;
    }
    body.NewMakeWayDepth = depth;
    body.NewMakeWayHome = body.MakeWayDepth != 0 ? body.MakeWayHome : grid.CellIndex(body.CellX, body.CellZ);
}

} // namespace GameEngine::PathfindingECS::MakeWay
