#pragma once

// A route over the polygons of a Detour mesh that does not pass a body that holds a crowd agent's way. Private to the
// Pathfinding module; CrowdManager owns one.

#include "Mathematics/Vector3.h"
#include "Types/Types.h"

#if GE_PATHFINDING_BACKEND_DETOUR

#include <DetourNavMesh.h>

#include <memory>
#include <span>

class dtNodePool;
class dtNodeQueue;
class dtQueryFilter;

namespace GameEngine::Pathfinding
{

// A body that holds a walker's way, in the mesh's chart-local frame. No route crosses a portal that lies all within
// Reach of Center across.
struct HeldBody
{
    Mathematics::Vector3 Center;
    // The unit direction across from the walker to the body.
    Mathematics::Vector3 Ahead;
    float32 Reach = 0.0f;
    // The polygon the body stands on when it leaves no room beside it, else 0. A route enters it only when it holds the
    // route's end, from the far side of the body; a route that starts in it leaves it on the near side only.
    dtPolyRef Polygon = 0;
};

// True when both ends of the portal from `left` to `right` lie within `reach` of `center` across.
bool IsPortalWithinReach(const Mathematics::Vector3& center, float32 reach, const Mathematics::Vector3& left,
                         const Mathematics::Vector3& right);

// Writes the first portal of `path` that `body` closes into `left` and `right`. False when it closes none, or when it
// closes the first by its polygon (HeldBody::Polygon), whose portals can lie beyond its reach.
bool FindPortalClosedByReach(const dtNavMesh& mesh, std::span<const dtPolyRef> path, const HeldBody& body,
                             Mathematics::Vector3& left, Mathematics::Vector3& right);

// A walker that asks for a try at another route in a step.
struct BypassTry
{
    int32 Agent = 0;
    // How long the walker has stalled, and its stall at its last try, 0 when it has not tried in this stall.
    float32 StalledSeconds = 0.0f;
    float32 TriedAtStall = 0.0f;
};

// True when `first` searches before `second`: the walker that waits longest since its last try, the lower Agent of two
// that wait as long. So each walker gets its try, however long the others have stalled.
bool SearchesFirst(const BypassTry& first, const BypassTry& second);

// The outcome of CrowdBypassSearch::FindRoute.
enum class BypassRouteStatus : uint8
{
    Found,
    // No route that does not pass the body reaches the end, or the route has more polygons than the output holds.
    NoRoute,
    // The search used all the nodes that it was given before it reached the end.
    OutOfNodes,
};

struct BypassRouteSearch
{
    BypassRouteStatus Status = BypassRouteStatus::NoRoute;
    // The nodes that the search used.
    int32 Nodes = 0;
};

// The A* of Detour's dtNavMeshQuery::findPath, with Detour's node pool and queue, its portal midpoints and the
// filter's area costs, so it picks a route as findPath does. It never enters an off-mesh connection: the engine bakes
// none (DetourNavMap refuses a tile that holds one).
class CrowdBypassSearch
{
public:
    CrowdBypassSearch();
    ~CrowdBypassSearch();
    CrowdBypassSearch(const CrowdBypassSearch&) = delete;
    CrowdBypassSearch& operator=(const CrowdBypassSearch&) = delete;

    // Allocates the node pool and the queue for searches of at most `maxNodes` polygons.
    void Initialize(int32 maxNodes);

    // Writes the cheapest route from `start` in polygon `startRef` to `end` in polygon `endRef` that does not pass
    // `body` into `outPath`, first polygon first, and its polygon count into `outCount`. The search uses at most
    // `maxNodes` nodes, and at most the pool's.
    BypassRouteSearch FindRoute(const dtNavMesh& mesh, const dtQueryFilter& filter, dtPolyRef startRef,
                                const Mathematics::Vector3& start, dtPolyRef endRef, const Mathematics::Vector3& end,
                                const HeldBody& body, int32 maxNodes, std::span<dtPolyRef> outPath, int32& outCount);

private:
    std::unique_ptr<dtNodePool> m_Nodes;
    std::unique_ptr<dtNodeQueue> m_Open;
};

} // namespace GameEngine::Pathfinding

#endif // GE_PATHFINDING_BACKEND_DETOUR
