#pragma once

// The records and the searches that the make-way decisions use: an agent's place and route at the end of a
// step, ring cells, back-out walks and pushes. Private to PathfindingECS.

#include "PathfindingECS/Components/NavigationAgentState.h"
#include "Systems/Navigation/NavigationMakeWayRule.h"
#include "Mathematics/Vector3.h"
#include "Pathfinding/PathfindingTypes.h"
#include "Types/Types.h"

#include <cstddef>
#include <memory_resource>
#include <optional>
#include <span>
#include <vector>

namespace GameEngine::Pathfinding
{
class GridMap;
class PathBuffer;
} // namespace GameEngine::Pathfinding

namespace GameEngine::PathfindingECS::MakeWay
{

// Rings of cells round an agent's cell that it looks in for a cell to make way to.
inline constexpr int32 kMakeWayRings = 3;
// The cells a back-out search expands at most: a corridor longer than this has no back-out.
inline constexpr std::size_t kBackOutCells = 64;
// The cells a search for a walk home expands at most. It expands toward the home first, so a walk home round a
// bend or two expands a small part of this.
inline constexpr std::size_t kHomeWalkCells = 4 * kBackOutCells;
// An agent within this distance of a leg cell's center has reached it.
inline constexpr float32 kLegReachedMeters = 1.0e-3f;
// Two points closer than this on the ground are one point: no direction joins them.
inline constexpr float32 kSamePointMeters = 1.0e-6f;
// MoveClearOfBodies samples a move at this fraction of a cell.
inline constexpr float32 kBodySampleCells = 0.25f;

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
    // Read from the agent: with no order it keeps its cell (NavigationAgent::GridBody is HoldsPlace).
    bool HoldPlace = false;
    // Read from the agent: it holds no cell (NavigationAgent::GridBody is NoCells). It is never a blocker, never
    // pushed and never makes way; it still passes and ends a make-way that it had.
    bool NoCells = false;
    // Read from the state: the depth of a standing make-way or walk back, 0 with no home, and the home cell.
    uint8 MakeWayDepth = 0;
    uint32 MakeWayHome = 0;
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
    uint8 NewMakeWayDepth = 0;
    uint32 NewMakeWayHome = 0;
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

// True when the agent has no order and walks back to the cell it made way from.
inline bool WalksHome(const Record& record)
{
    return !record.Walking && record.MakeWayFor == 0 && record.MakeWayStage == Components::NavigationMakeWayStage::ToHome;
}

// True when the agent makes way or walks back: it ends a chain of refused agents and is never a cycle member.
inline bool MakesWay(const Record& record)
{
    return record.MakeWayFor != 0 || WalksHome(record);
}

// True when the agent moves on for its own sake: it has an order, makes way or walks back. A make-way for an
// agent that does not move on ends.
inline bool MovesOn(const Record& record)
{
    return record.Walking || MakesWay(record);
}

// How a back-out search treats the cells that the passer's body holds.
enum class PasserCells : uint8
{
    Refused,
    // The walk may go through them: the passer steps aside before the walker gets there.
    PassThrough,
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

inline constexpr std::size_t kNoNode = ~std::size_t{0};

// A walk's node is at most kBackOutCells steps from its start, as each node's parent is one of the first
// kBackOutCells nodes, and a step moves at most one cell on each axis: its cells lie in this square round the start.
inline constexpr std::size_t kWalkWindowSide = 2 * kBackOutCells + 1;
inline constexpr std::size_t kWalkWindowWords = (kWalkWindowSide * kWalkWindowSide + 63) / 64;

// A body on a back-out's walk that is pushed for the same passer: where the walk meets it, and its own walk.
struct Push
{
    Record* Body = nullptr;
    uint32 Steps = 0;
    uint32 Via = 0;
    uint32 Cell = 0;
    float32 Until = 0.0f;
};

// A node that a walk home has reached and not expanded yet: its steps from the start, and those plus the cells
// left to the home on the larger axis.
struct OpenNode
{
    uint32 Estimate = 0;
    uint32 Steps = 0;
    uint32 Node = 0;
};

// The back-out's lists, in the pass's scratch memory: a member's walk, a pushed body's walk, the passer's
// route, the pushes of the member in hand and those of the chosen yielder, and the visited marks of one search.
struct BackOutLists
{
    explicit BackOutLists(std::pmr::memory_resource& memory)
        : Walk{&memory}, PushWalk{&memory}, Route{&memory}, Trial{&memory}, Pushes{&memory}, Open{&memory},
          Visited(kWalkWindowWords, 0, &memory)
    {
    }
    std::pmr::vector<WalkNode> Walk;
    std::pmr::vector<WalkNode> PushWalk;
    std::pmr::vector<Mathematics::Vector3> Route;
    std::pmr::vector<Push> Trial;
    std::pmr::vector<Push> Pushes;
    // The nodes of a walk home that are not expanded yet, as a heap.
    std::pmr::vector<OpenNode> Open;
    // One bit for each cell of the kWalkWindowSide square round the start of the search in hand.
    std::pmr::vector<uint64> Visited;
};

// The nearest cell, in rings 1 to kMakeWayRings round `self`'s cell, that `self` can walk to straight
// from its cell's center and stand in off `other`'s route; the first in scan order on equal distances.
// False when none. StepAside walks that same line: first to the center, then to the cell.
bool FindAsideCell(const Pathfinding::GridMap& grid, const Record& self, const Record& other,
                   std::span<const PickedCell> picked, float32 currentTime, uint32& outCell, float32& outDistance);

// The route of `passer` in offsets from its grid's origin: where it stands, then its path from its current
// point on, read from the path buffer for at most kBackOutCells cells of length. Its two waypoints when it
// has no path. OffRoute sees only the next two waypoints, which a corridor with bends outruns.
void ReadRoute(const Pathfinding::GridMap& grid, const Pathfinding::PathBuffer& paths, const Record& passer,
               std::pmr::vector<Mathematics::Vector3>& route);

// The last cell before the end of the walk that ends at nodes[end] that the footprint of `passer` covers on
// `route`: the passer goes through it, and then the walker stands clear (StandsInViaCell). `fallback` when none.
uint32 LastOnRouteCell(const Pathfinding::GridMap& grid, std::span<const WalkNode> nodes, std::size_t end,
                       std::span<const Mathematics::Vector3> route, const Record& passer, uint32 fallback);

Record* FindRecord(std::span<Record> records, uint32 id);

// True when a walk that makes way for `passer` may push `body`, not the passer: `body` makes no way, or makes way
// for the same passer and is short of its aside cell. `body` has an order, or with `pushesStanding` it has none and
// does not hold its place or walk back. A body with no cells is never pushed.
bool Pushable(const Record* body, const Record& passer, const Pathfinding::GridMap& grid, bool pushesStanding);

// The cell that `passer` walks to: its destination's cell, or its home while it walks back. False when none.
bool PasserGoalCell(const Pathfinding::GridMap& grid, const Record& passer, uint32& cellX, uint32& cellZ);

// Breadth-first from cell `start` over unpicked cells that `self` can back into, at most kBackOutCells expanded:
// to `goal`, or else to the nearest free cell off `route` that is not the passer's goal. Returns the end's index
// in `nodes`, or kNoNode. A walker with no order never goes through the passer's goal (CanBackInto).
std::size_t SearchWalk(const Pathfinding::GridMap& grid, const Record& self, const Record& passer, uint32 start,
                       std::optional<uint32> goal, std::span<const Mathematics::Vector3> route,
                       std::span<const PickedCell> picked, std::span<Record> records, float32 currentTime,
                       std::pmr::vector<WalkNode>& nodes, std::span<uint64> visited, PasserCells passerCells);

// A walk home of `self` on the solver's graph from cell `start` to cell `home`, past walls only (the movement waits
// for bodies), within kBackOutCells cells of the start on each axis: a best-first search toward the home, at most
// kHomeWalkCells expanded, in `lists.Walk`. Returns the home's index in `lists.Walk`, or kNoNode.
std::size_t SearchHomeWalk(const Pathfinding::GridMap& grid, const Record& self, uint32 start, uint32 home,
                           BackOutLists& lists);

// A back-out holds 2 s and twice its walk's time: the agent walks back out, then the other agent comes through.
float32 BackOutUntil(const Pathfinding::GridMap& grid, const Record& self, uint32 steps, float32 currentTime);

// The bodies on the walk that ends at nodes[end] that do not make way yet, each once, with the steps to the
// first cell of the walk that holds it; the rear (the most steps) first, equal steps in agent id order.
void BodiesOnWalk(const Pathfinding::GridMap& grid, std::span<Record> records, const Record& self,
                  std::span<const WalkNode> nodes, std::size_t end, float32 currentTime, std::pmr::vector<Push>& pushes);

// The capacity check: each body in `lists.Trial`, from the rear, gets a walk of its own from its cell to a
// free cell off `route` that no other agent picked; each cell found is picked. False when one body has none. A body
// whose walk is off the route from its own cell on takes `via`, the yielder's via cell.
bool FindPushCells(const Pathfinding::GridMap& grid, std::span<Record> records, const Record& passer, uint32 via,
                   std::pmr::vector<PickedCell>& picked, BackOutLists& lists, float32 currentTime);

// Decides that `body` makes way for `passer` along its walk, from its own cell's center, in the same pass. A body
// with no order takes `depth` and a home (SetStandingHome).
void MakeWayAlong(Record& body, const Record& passer, const Pathfinding::GridMap& grid, uint32 via, uint32 cell,
                  float32 until, std::pmr::vector<PickedCell>& picked, uint8 depth);

// Gives `body`, when it has no order, the depth of the make-way it starts and its home: the home it has already,
// or the cell it stands in. A body with an order gets depth 0 and no home.
void SetStandingHome(Record& body, const Pathfinding::GridMap& grid, uint8 depth);

} // namespace GameEngine::PathfindingECS::MakeWay
