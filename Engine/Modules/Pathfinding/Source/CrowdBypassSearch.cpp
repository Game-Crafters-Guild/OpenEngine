#include "CrowdBypassSearch.h"

#if GE_PATHFINDING_BACKEND_DETOUR

#include <DetourCommon.h>
#include <DetourNavMeshQuery.h>
#include <DetourNode.h>

#include <memory>

namespace GameEngine::Pathfinding
{

namespace
{

// Detour's findPath scales its distance heuristic by this, so that A* stays admissible.
constexpr float32 kHeuristicScale = 0.999f;
// Detour's link limits are fractions of an edge in steps of 1/kFullLinkLimit.
constexpr uint8 kFullLinkLimit = 255;
constexpr float32 kLinkLimitScale = 1.0f / static_cast<float32>(kFullLinkLimit);
constexpr uint8 kNoTileSide = 0xff;

// The portal of `link` out of `poly`, as Detour's getPortalPoints: the shared edge, cut to the link's limits on a tile
// border.
void PortalOf(const dtMeshTile& tile, const dtPoly& poly, const dtLink& link, Mathematics::Vector3& left,
              Mathematics::Vector3& right)
{
    const float32* first = &tile.verts[poly.verts[link.edge] * 3];
    const float32* second = &tile.verts[poly.verts[(link.edge + 1) % poly.vertCount] * 3];
    float32 low = 0.0f;
    float32 high = 1.0f;
    if (link.side != kNoTileSide && (link.bmin != 0 || link.bmax != kFullLinkLimit))
    {
        low = static_cast<float32>(link.bmin) * kLinkLimitScale;
        high = static_cast<float32>(link.bmax) * kLinkLimitScale;
    }
    dtVlerp(left.v, first, second, low);
    dtVlerp(right.v, first, second, high);
}

// True when `body` closes the step from `from` into `to` across the portal from `left` to `right` (HeldBody).
bool BodyClosesStep(const HeldBody& body, dtPolyRef from, dtPolyRef to, dtPolyRef endRef,
                    const Mathematics::Vector3& left, const Mathematics::Vector3& right)
{
    if (IsPortalWithinReach(body.Center, body.Reach, left, right))
        return true;
    if (body.Polygon == 0 || (from != body.Polygon && to != body.Polygon))
        return false;
    if (to == body.Polygon && to != endRef)
        return true;
    const float32 midX = 0.5f * (left.x + right.x) - body.Center.x;
    const float32 midZ = 0.5f * (left.z + right.z) - body.Center.z;
    const float32 beyond = midX * body.Ahead.x + midZ * body.Ahead.z;
    return to == body.Polygon ? beyond < 0.0f : beyond > 0.0f;
}

// The link of `poly` to the polygon `next`, or nullptr.
const dtLink* LinkTo(const dtMeshTile& tile, const dtPoly& poly, dtPolyRef next)
{
    for (uint32 index = poly.firstLink; index != DT_NULL_LINK; index = tile.links[index].next)
    {
        if (tile.links[index].ref == next)
            return &tile.links[index];
    }
    return nullptr;
}

} // namespace

bool IsPortalWithinReach(const Mathematics::Vector3& center, float32 reach, const Mathematics::Vector3& left,
                         const Mathematics::Vector3& right)
{
    const float32 reachSquared = reach * reach;
    return dtVdist2DSqr(left.v, center.v) < reachSquared && dtVdist2DSqr(right.v, center.v) < reachSquared;
}

bool FindPortalClosedByReach(const dtNavMesh& mesh, std::span<const dtPolyRef> path, const HeldBody& body,
                             Mathematics::Vector3& left, Mathematics::Vector3& right)
{
    for (std::size_t step = 0; step + 1 < path.size(); ++step)
    {
        const dtMeshTile* tile = nullptr;
        const dtPoly* poly = nullptr;
        if (dtStatusFailed(mesh.getTileAndPolyByRef(path[step], &tile, &poly)))
            return false;
        const dtLink* link = LinkTo(*tile, *poly, path[step + 1]);
        if (!link)
            return false;
        PortalOf(*tile, *poly, *link, left, right);
        if (BodyClosesStep(body, path[step], path[step + 1], path.back(), left, right))
            return IsPortalWithinReach(body.Center, body.Reach, left, right);
    }
    return false;
}

bool SearchesFirst(const BypassTry& first, const BypassTry& second)
{
    const float32 firstWait = first.StalledSeconds - first.TriedAtStall;
    const float32 secondWait = second.StalledSeconds - second.TriedAtStall;
    return firstWait > secondWait || (firstWait == secondWait && first.Agent < second.Agent);
}

CrowdBypassSearch::CrowdBypassSearch() = default;
CrowdBypassSearch::~CrowdBypassSearch() = default;

void CrowdBypassSearch::Initialize(int32 maxNodes)
{
    const auto hashSize = static_cast<int32>(dtNextPow2(static_cast<uint32>(maxNodes / 4)));
    m_Nodes = std::make_unique<dtNodePool>(maxNodes, hashSize);
    m_Open = std::make_unique<dtNodeQueue>(maxNodes);
}

BypassRouteSearch CrowdBypassSearch::FindRoute(const dtNavMesh& mesh, const dtQueryFilter& filter,
                                               dtPolyRef startRef, const Mathematics::Vector3& start, dtPolyRef endRef,
                                               const Mathematics::Vector3& end, const HeldBody& body, int32 maxNodes,
                                               std::span<dtPolyRef> outPath, int32& outCount)
{
    outCount = 0;
    if (!m_Nodes || !m_Open || outPath.empty() || !mesh.isValidPolyRef(startRef) || !mesh.isValidPolyRef(endRef))
        return {};
    if (maxNodes < 1)
        return {BypassRouteStatus::OutOfNodes, 0};
    m_Nodes->clear();
    m_Open->clear();
    dtNode* startNode = m_Nodes->getNode(startRef);
    dtVcopy(startNode->pos, start.v);
    startNode->pidx = 0;
    startNode->cost = 0.0f;
    startNode->total = dtVdist(start.v, end.v) * kHeuristicScale;
    startNode->id = startRef;
    startNode->flags = DT_NODE_OPEN;
    m_Open->push(startNode);

    // Detour defines the default passFilter and getCost inline in its .cpp. Use the filter's public
    // flags and area costs here so the search works when the library emits no out-of-line copies.
    const uint16 includeFlags = filter.getIncludeFlags();
    const uint16 excludeFlags = filter.getExcludeFlags();
    dtNode* reached = nullptr;
    bool outOfNodes = false;
    while (!m_Open->empty())
    {
        dtNode* best = m_Open->pop();
        best->flags = static_cast<uint8>((best->flags & ~DT_NODE_OPEN) | DT_NODE_CLOSED);
        if (best->id == endRef)
        {
            reached = best;
            break;
        }
        const dtMeshTile* bestTile = nullptr;
        const dtPoly* bestPoly = nullptr;
        mesh.getTileAndPolyByRefUnsafe(best->id, &bestTile, &bestPoly);
        const dtPolyRef parentRef = best->pidx == 0 ? 0 : m_Nodes->getNodeAtIdx(best->pidx)->id;
        for (uint32 index = bestPoly->firstLink; index != DT_NULL_LINK; index = bestTile->links[index].next)
        {
            const dtLink& link = bestTile->links[index];
            const dtPolyRef nextRef = link.ref;
            if (nextRef == 0 || nextRef == parentRef)
                continue;
            const dtMeshTile* nextTile = nullptr;
            const dtPoly* nextPoly = nullptr;
            mesh.getTileAndPolyByRefUnsafe(nextRef, &nextTile, &nextPoly);
            if ((nextPoly->flags & includeFlags) == 0 || (nextPoly->flags & excludeFlags) != 0 ||
                nextPoly->getType() == DT_POLYTYPE_OFFMESH_CONNECTION)
                continue;
            Mathematics::Vector3 left;
            Mathematics::Vector3 right;
            PortalOf(*bestTile, *bestPoly, link, left, right);
            if (BodyClosesStep(body, best->id, nextRef, endRef, left, right))
                continue;
            const uint8 crossSide = link.side != kNoTileSide ? static_cast<uint8>(link.side >> 1) : 0;
            // At the limit, a search still reaches the nodes that it holds, as Detour's does at the end of its pool.
            dtNode* next = m_Nodes->getNodeCount() < maxNodes ? m_Nodes->getNode(nextRef, crossSide)
                                                              : m_Nodes->findNode(nextRef, crossSide);
            if (!next)
            {
                outOfNodes = true;
                continue;
            }
            if (next->flags == 0)
                dtVlerp(next->pos, left.v, right.v, 0.5f);
            float32 cost = best->cost + dtVdist(best->pos, next->pos) * filter.getAreaCost(bestPoly->getArea());
            float32 heuristic = 0.0f;
            if (nextRef == endRef)
                cost += dtVdist(next->pos, end.v) * filter.getAreaCost(nextPoly->getArea());
            else
                heuristic = dtVdist(next->pos, end.v) * kHeuristicScale;
            const float32 total = cost + heuristic;
            if ((next->flags & (DT_NODE_OPEN | DT_NODE_CLOSED)) != 0 && total >= next->total)
                continue;
            next->pidx = m_Nodes->getNodeIdx(best);
            next->id = nextRef;
            next->flags = static_cast<uint8>(next->flags & ~DT_NODE_CLOSED);
            next->cost = cost;
            next->total = total;
            if ((next->flags & DT_NODE_OPEN) != 0)
            {
                m_Open->modify(next);
            }
            else
            {
                next->flags = static_cast<uint8>(next->flags | DT_NODE_OPEN);
                m_Open->push(next);
            }
        }
    }
    const int32 nodes = m_Nodes->getNodeCount();
    if (!reached)
        return {outOfNodes ? BypassRouteStatus::OutOfNodes : BypassRouteStatus::NoRoute, nodes};

    int32 count = 0;
    for (const dtNode* node = reached; node; node = node->pidx != 0 ? m_Nodes->getNodeAtIdx(node->pidx) : nullptr)
        ++count;
    if (count > static_cast<int32>(outPath.size()))
        return {BypassRouteStatus::NoRoute, nodes};
    int32 slot = count;
    for (const dtNode* node = reached; node; node = node->pidx != 0 ? m_Nodes->getNodeAtIdx(node->pidx) : nullptr)
        outPath[static_cast<std::size_t>(--slot)] = node->id;
    outCount = count;
    return {BypassRouteStatus::Found, nodes};
}

} // namespace GameEngine::Pathfinding

#endif // GE_PATHFINDING_BACKEND_DETOUR
