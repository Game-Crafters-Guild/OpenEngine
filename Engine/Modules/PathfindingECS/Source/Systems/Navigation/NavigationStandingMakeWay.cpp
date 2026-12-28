#include "Systems/Navigation/NavigationStandingMakeWay.h"

#include "Mathematics/Geometry.h"
#include "Pathfinding/GridMap.h"
#include "Pathfinding/NavigationWorld.h"
#include "Pathfinding/PathBuffer.h"

#include <algorithm>

namespace GameEngine::PathfindingECS::MakeWay
{

namespace
{

// True when `stander` may make way now by the rule (MakeWay::MayMakeWay), holds cells and is not decided yet. A
// walker that walks back counts as standing once its walk is refused.
bool StanderMayMakeWay(const Record& stander, float32 currentTime)
{
    const bool makesWay = stander.MakeWayFor != 0 || (WalksHome(stander) && stander.BlockedBy == 0);
    return !stander.NoCells && stander.Choice == Decision::None &&
           MayMakeWay(stander.Walking, stander.HoldPlace, makesWay, stander.BlockedRetryTime, currentTime);
}

Mathematics::Vector3 CenterOf(const Pathfinding::GridMap& grid, uint32 cell)
{
    uint32 cellX = 0;
    uint32 cellZ = 0;
    grid.CellFromIndex(cell, cellX, cellZ);
    return grid.CellCenter(cellX, cellZ);
}

// The passer as the searches see it: a walker that walks back goes to its leg cell's center, then to its home.
Record PasserView(const Pathfinding::GridMap& grid, const Record& passer)
{
    Record view = passer;
    if (WalksHome(passer))
    {
        view.Waypoint = CenterOf(grid, passer.MakeWayLeg);
        view.NextWaypoint = CenterOf(grid, passer.MakeWayHome);
    }
    return view;
}

void ReadPasserRoute(const Pathfinding::GridMap& grid, const Pathfinding::PathBuffer& paths, const Record& view,
                     std::pmr::vector<Mathematics::Vector3>& route)
{
    if (!WalksHome(view))
        return ReadRoute(grid, paths, view, route);
    route.clear();
    route.push_back(view.Position);
    route.push_back(view.Waypoint);
    route.push_back(view.NextWaypoint);
}

// The index of the first cell after the start of the walk that ends at nodes[end].
std::size_t FirstStep(std::span<const WalkNode> nodes, std::size_t end)
{
    std::size_t step = end;
    while (nodes[step].From != 0)
        step = nodes[step].From;
    return step;
}

void DecideStanding(Record& stander, const Record& passer, const Pathfinding::GridMap& grid, uint32 via, uint32 cell,
                    float32 until, Components::NavigationMakeWayStage stage, uint8 depth,
                    std::pmr::vector<PickedCell>& picked)
{
    stander.Choice = Decision::MakeWay;
    stander.NewMakeWayFor = passer.Id;
    stander.NewMakeWayVia = via;
    stander.NewMakeWayCell = cell;
    stander.NewMakeWayLeg = grid.CellIndex(stander.CellX, stander.CellZ);
    stander.NewMakeWayUntil = until;
    stander.NewMakeWayStage = stage;
    SetStandingHome(stander, grid, depth);
    picked.push_back({stander.MapIndex, cell});
}

// Rule 1: a ring cell off the passer's route that is not the passer's goal.
bool StepAsideFor(Record& stander, const Record& passer, const Pathfinding::GridMap& grid, uint8 depth,
                  std::pmr::vector<PickedCell>& picked, float32 currentTime)
{
    const std::size_t mark = picked.size();
    uint32 goalX = 0;
    uint32 goalZ = 0;
    if (PasserGoalCell(grid, passer, goalX, goalZ))
        picked.push_back({stander.MapIndex, grid.CellIndex(goalX, goalZ)});
    uint32 cell = 0;
    float32 distance = 0.0f;
    const bool found = FindAsideCell(grid, stander, passer, picked, currentTime, cell, distance);
    picked.resize(mark);
    if (!found)
        return false;
    DecideStanding(stander, passer, grid, grid.CellIndex(stander.CellX, stander.CellZ), cell,
                   currentTime + kMakeWayHoldSeconds, Components::NavigationMakeWayStage::ToViaCell, depth, picked);
    return true;
}

// Rule 2: a back-out along the passage to a free cell off the passer's route; the walkers on the walk, with or
// without an order, are pushed, each to a free cell of its own.
bool BackOutFor(Record& stander, const Record& passer, const Pathfinding::GridMap& grid, uint8 depth,
                std::span<Record> records, std::pmr::vector<PickedCell>& picked, BackOutLists& lists, float32 currentTime)
{
    const uint32 start = grid.CellIndex(stander.CellX, stander.CellZ);
    const std::size_t end = SearchWalk(grid, stander, passer, start, std::nullopt, lists.Route, picked, records,
                                       currentTime, lists.Walk, lists.Visited, PasserCells::Refused);
    if (end == kNoNode)
        return false;
    const uint32 cell = lists.Walk[end].Cell;
    const uint32 via = LastOnRouteCell(grid, lists.Walk, end, lists.Route, passer, start);
    const float32 until = BackOutUntil(grid, stander, lists.Walk[end].Steps, currentTime);
    BodiesOnWalk(grid, records, stander, lists.Walk, end, currentTime, lists.Trial);
    const std::size_t mark = picked.size();
    picked.push_back({stander.MapIndex, cell});
    const bool room = FindPushCells(grid, records, passer, via, picked, lists, currentTime);
    picked.resize(mark);
    if (!room)
        return false;
    DecideStanding(stander, passer, grid, via, cell, until, Components::NavigationMakeWayStage::ToWalkStart, depth,
                   picked);
    for (const Push& push : lists.Trial)
        MakeWayAlong(*push.Body, passer, grid, push.Via, push.Cell, push.Until, picked, depth);
    return true;
}

// Rule 3: the stander leaves through the passer's cell, which is often its only way out of a passage, to a free
// cell off the passer's route, while the passer steps to a ring cell off that walk. The passer then comes through.
// A passer with no cells never makes way.
bool LetOutThrough(Record& stander, Record& passer, const Record& view, const Pathfinding::GridMap& grid, uint8 depth,
                   std::span<Record> records, std::pmr::vector<PickedCell>& picked, BackOutLists& lists,
                   float32 currentTime)
{
    if (passer.NoCells)
        return false;
    const uint32 start = grid.CellIndex(stander.CellX, stander.CellZ);
    const std::size_t end = SearchWalk(grid, stander, view, start, std::nullopt, lists.Route, picked, records,
                                       currentTime, lists.Walk, lists.Visited, PasserCells::PassThrough);
    if (end == kNoNode)
        return false;
    BodiesOnWalk(grid, records, stander, lists.Walk, end, currentTime, lists.Trial);
    if (std::any_of(lists.Trial.begin(), lists.Trial.end(), [&passer](const Push& push) { return push.Body != &passer; }))
        return false;
    const uint32 cell = lists.Walk[end].Cell;
    Record walk = stander;
    walk.Waypoint = CenterOf(grid, lists.Walk[FirstStep(lists.Walk, end)].Cell);
    walk.NextWaypoint = CenterOf(grid, cell);
    const std::size_t mark = picked.size();
    picked.push_back({stander.MapIndex, cell});
    uint32 aside = 0;
    float32 distance = 0.0f;
    const bool found = FindAsideCell(grid, passer, walk, picked, currentTime, aside, distance);
    picked.resize(mark);
    if (!found)
        return false;
    // The passer comes through the stander's own cell (the via cell) after the stander has left it.
    const float32 until = BackOutUntil(grid, stander, lists.Walk[end].Steps, currentTime);
    DecideStanding(stander, passer, grid, start, cell, until, Components::NavigationMakeWayStage::ToWalkStart, depth,
                   picked);
    const uint32 passerCell = grid.CellIndex(passer.CellX, passer.CellZ);
    passer.Choice = Decision::MakeWay;
    passer.NewMakeWayFor = stander.Id;
    passer.NewMakeWayVia = passerCell;
    passer.NewMakeWayCell = aside;
    passer.NewMakeWayLeg = passerCell;
    passer.NewMakeWayUntil = until;
    passer.NewMakeWayStage = Components::NavigationMakeWayStage::ToViaCell;
    SetStandingHome(passer, grid, passer.MakeWayDepth);
    picked.push_back({passer.MapIndex, aside});
    return true;
}

void EndWalkHome(Record& walker)
{
    walker.MakeWayStage = Components::NavigationMakeWayStage::ToViaCell;
    walker.MakeWayDepth = 0;
}

// Moves a walk back on to its next leg once its walker stands on its leg cell's center.
void AdvanceWalkHome(Record& walker, const Pathfinding::GridMap& grid, BackOutLists& lists, float32 currentTime)
{
    if (currentTime >= walker.MakeWayUntil)
        return EndWalkHome(walker);
    if (Mathematics::GroundDistance(walker.Position, CenterOf(grid, walker.MakeWayLeg)) > kLegReachedMeters)
        return;
    if (walker.MakeWayLeg == walker.MakeWayHome)
    {
        walker.MakeWayStage = Components::NavigationMakeWayStage::AtHome;
        return;
    }
    const std::size_t end = SearchHomeWalk(grid, walker, walker.MakeWayLeg, walker.MakeWayHome, lists);
    if (end == kNoNode)
        return EndWalkHome(walker);
    walker.MakeWayLeg = lists.Walk[FirstStep(lists.Walk, end)].Cell;
    walker.MakeWayUntil = currentTime + kWalkHomeGiveUpSeconds;
}

} // namespace

void DecideStandingMakeWay(Record& stander, Record& passer, uint8 depth, std::span<Record> records,
                           Pathfinding::NavigationWorld& navWorld, std::pmr::vector<PickedCell>& picked,
                           BackOutLists& lists, float32 currentTime)
{
    const auto* grid = navWorld.GetGridMap({stander.MapIndex, stander.MapGeneration});
    if (!grid || !StanderMayMakeWay(stander, currentTime))
        return;
    stander.Searched = true;
    const Record view = PasserView(*grid, passer);
    ReadPasserRoute(*grid, navWorld.GetPathBuffer(), view, lists.Route);
    if (!StepAsideFor(stander, view, *grid, depth, picked, currentTime) &&
        !BackOutFor(stander, view, *grid, depth, records, picked, lists, currentTime))
        LetOutThrough(stander, passer, view, *grid, depth, records, picked, lists, currentTime);
}

void DecideWalkBackRefusals(std::span<Record> records, Pathfinding::NavigationWorld& navWorld,
                            std::pmr::vector<PickedCell>& picked, BackOutLists& lists, float32 currentTime)
{
    for (Record& walker : records)
    {
        // A walker that this pass already told to make way does not move another.
        const uint8 depth = DepthOfStandingMakeWay(walker.Walking, WalksHome(walker), walker.MakeWayDepth);
        if (walker.Choice != Decision::None || !WalksHome(walker) || walker.BlockedBy == 0 || walker.BlockedBy != walker.LastBlockedBy ||
            depth == 0)
            continue;
        Record* stander = FindRecord(records, walker.BlockedBy);
        if (stander && stander->MapIndex == walker.MapIndex && stander->MapGeneration == walker.MapGeneration)
            DecideStandingMakeWay(*stander, walker, depth, records, navWorld, picked, lists, currentTime);
    }
}

void StartWalkHome(Record& walker, const Pathfinding::GridMap& grid, float32 currentTime)
{
    walker.MakeWayStage = Components::NavigationMakeWayStage::ToHome;
    walker.MakeWayLeg = grid.CellIndex(walker.CellX, walker.CellZ);
    walker.MakeWayUntil = currentTime + kWalkHomeGiveUpSeconds;
}

void AdvanceWalksHome(std::span<Record> records, Pathfinding::NavigationWorld& navWorld, BackOutLists& lists,
                      float32 currentTime)
{
    for (Record& walker : records)
    {
        if (!WalksHome(walker))
            continue;
        if (const auto* grid = navWorld.GetGridMap({walker.MapIndex, walker.MapGeneration}))
            AdvanceWalkHome(walker, *grid, lists, currentTime);
    }
}

} // namespace GameEngine::PathfindingECS::MakeWay
