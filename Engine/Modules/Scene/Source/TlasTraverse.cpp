#include "TlasInternal.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <limits>
#include <optional>
#include <vector>

namespace GameEngine::Scene::Internal
{

namespace
{

// Below this size a direction component counts as parallel to its axis in the slab tests.
constexpr float32 kParallelDirection = 1e-7f;

// Slab test for ray-vs-AABB. Returns true on hit; tEnter/tExit in ray param.
inline bool RayAabb(const Mathematics::Ray3D& ray, const AABB& box,
                    float32 tMax, float32& tEnter, float32& tExit)
{
    float32 tmin = 0.0f;
    float32 tmax = tMax;

    for (int axis = 0; axis < 3; ++axis)
    {
        const float32 dir = axis == 0 ? ray.direction.x
                          : axis == 1 ? ray.direction.y : ray.direction.z;
        const float32 ori = axis == 0 ? ray.origin.x
                          : axis == 1 ? ray.origin.y : ray.origin.z;
        const float32 mn  = axis == 0 ? box.min.x : axis == 1 ? box.min.y : box.min.z;
        const float32 mx  = axis == 0 ? box.max.x : axis == 1 ? box.max.y : box.max.z;

        if (std::abs(dir) < kParallelDirection)
        {
            if (ori < mn || ori > mx) return false;
        }
        else
        {
            float32 invD = 1.0f / dir;
            float32 t0 = (mn - ori) * invD;
            float32 t1 = (mx - ori) * invD;
            if (t0 > t1) std::swap(t0, t1);
            tmin = std::max(tmin, t0);
            tmax = std::min(tmax, t1);
            if (tmin > tmax) return false;
        }
    }
    tEnter = tmin;
    tExit  = tmax;
    return true;
}

inline bool FrustumAabb(std::span<const Mathematics::Plane> planes, const AABB& b)
{
    // Per-plane test: AABB rejected if entirely on the negative side of
    // any plane. Plane has inward-pointing normal; positive halfspace
    // means inside the frustum.
    for (const auto& p : planes)
    {
        // Find the corner of the AABB most aligned with -plane.normal
        // (the "positive vertex"); if even that corner is outside, reject.
        Vector3 pv{
            p.normal.x >= 0.0f ? b.max.x : b.min.x,
            p.normal.y >= 0.0f ? b.max.y : b.min.y,
            p.normal.z >= 0.0f ? b.max.z : b.min.z,
        };
        const float32 dot = p.normal.x * pv.x + p.normal.y * pv.y + p.normal.z * pv.z + p.d;
        if (dot < 0.0f) return false;
    }
    return true;
}

inline bool LeafPassesFilter(const TlasLeaf& leaf, Rendering::RenderLayerMask layerMask,
                             std::span<const GameEngine::ECS::EntityHandle> ignore)
{
    if (!leaf.LayerMask.Intersects(layerMask)) return false;
    for (const auto& e : ignore)
        if (e == leaf.Entity) return false;
    return true;
}

inline TlasInstance ToInstance(const TlasLeaf& leaf)
{
    TlasInstance inst;
    inst.Entity       = leaf.Entity;
    inst.LayerMask    = leaf.LayerMask;
    inst.InstanceMask = leaf.InstanceMask;
    return inst;
}

}  // anon namespace

uint32 TraverseRay(const SectorState& sector,
                   const Mathematics::Ray3D& ray,
                   const TraverseRayOptions& options,
                   FunctionRef<bool(const TlasInstance&,
                                    float32 tEnter,
                                    float32 tExit)> visit)
{
    if (sector.Nodes.empty()) return 0u;

    // Collect candidate (leaf-index, tEnter, tExit) tuples, sort them by
    // entry t, then dispatch. The caller holds the shared lock for the whole
    // traversal, the callbacks included.

    struct Candidate {
        uint32  leafIdx;
        float32 tEnter;
        float32 tExit;
    };
    std::array<uint32, kMaxStackDepth> stack;
    int sp = 0;
    stack[sp++] = 0u;  // root

    // Reused scratch (function-local; small).
    std::vector<Candidate> hits;
    hits.reserve(64);

    uint32 visited = 0u;
    while (sp > 0)
    {
        const uint32 nodeIdx = stack[--sp];
        const auto& node = sector.Nodes[nodeIdx];

        float32 te, tx;
        if (!RayAabb(ray, node.Bounds, options.MaxDistance, te, tx))
            continue;

        if (node.LeafCount > 0u)
        {
            for (uint32 i = 0; i < node.LeafCount; ++i)
            {
                const uint32 leafIdx = node.FirstLeaf + i;
                const auto& leaf = sector.Leaves[leafIdx];
                if (!LeafPassesFilter(leaf, options.LayerMask, options.IgnoreEntities))
                    continue;
                float32 lte, ltx;
                if (!RayAabb(ray, leaf.Bounds, options.MaxDistance, lte, ltx))
                    continue;
                hits.push_back({leafIdx, lte, ltx});
                ++visited;
            }
        }
        else
        {
            if (sp + 2 <= static_cast<int>(stack.size()))
            {
                stack[sp++] = node.Right;
                stack[sp++] = node.Left;
            }
        }
    }

    std::sort(hits.begin(), hits.end(),
              [](const Candidate& a, const Candidate& b) { return a.tEnter < b.tEnter; });

    for (const auto& h : hits)
    {
        const TlasInstance inst = ToInstance(sector.Leaves[h.leafIdx]);
        if (!visit(inst, h.tEnter, h.tExit))
            break;
    }
    return visited;
}

uint32 TraverseFrustum(const SectorState& sector,
                       std::span<const Mathematics::Plane> planes,
                       const TraverseFrustumOptions& options,
                       FunctionRef<void(const TlasInstance&)> visit)
{
    if (sector.Nodes.empty() || planes.empty()) return 0u;

    std::array<uint32, kMaxStackDepth> stack;
    int sp = 0;
    stack[sp++] = 0u;

    std::vector<uint32> hits;
    hits.reserve(64);

    while (sp > 0)
    {
        const uint32 nodeIdx = stack[--sp];
        const auto& node = sector.Nodes[nodeIdx];

        if (!FrustumAabb(planes, node.Bounds))
            continue;

        if (node.LeafCount > 0u)
        {
            for (uint32 i = 0; i < node.LeafCount; ++i)
            {
                const uint32 leafIdx = node.FirstLeaf + i;
                const auto& leaf = sector.Leaves[leafIdx];
                if (!leaf.LayerMask.Intersects(options.LayerMask)) continue;
                if (!FrustumAabb(planes, leaf.Bounds)) continue;
                hits.push_back(leafIdx);
            }
        }
        else
        {
            if (sp + 2 <= static_cast<int>(stack.size()))
            {
                stack[sp++] = node.Right;
                stack[sp++] = node.Left;
            }
        }
    }

    for (uint32 idx : hits)
        visit(ToInstance(sector.Leaves[idx]));
    return static_cast<uint32>(hits.size());
}

// ---- Cross-sector traversal entry points ---------------------------------
// The tree over the occupied sectors chooses the sectors of a query, and each sector runs the kernel in
// its own frame, so the kernel sees small values at any distance from the world origin. Each entry of
// the oversize list is tested in its own frame.

namespace
{

// A node of the tree over the occupied sectors that the ray enters, with the ray's entry into its cells.
struct TopLevelEntry
{
    double TEnter = 0.0;
    uint32 Node   = 0u;
};

// A hit of one sector or of the oversize list, with its distances from the ray's exact origin.
struct SectorRayHit
{
    TlasInstance Inst;
    float32      TEnter;
    float32      TExit;
};

// A dedup set past this many buckets is freed at the end of its query: a later query clears at most
// this many buckets, and a query that visits more entities allocates its set again.
constexpr std::size_t kMaxRetainedVisitedBuckets = 1024u;

// The scratch of one traversal: the ray's nodes to visit and its hits to dispatch, each a min-heap by
// entry, and the entities that the query visited.
struct TraversalScratch
{
    std::vector<TopLevelEntry>             Frontier;
    std::vector<SectorRayHit>              Waiting;
    FastHashSet<GameEngine::ECS::EntityHandle, GameEngine::ECS::EntityHandleHash> Visited;
    bool                                   InUse = false;
    // Test seam: the sectors that the last ray traversal on this thread tested. The traversal writes it
    // only in the thread's own scratch, never in a nested lease's scratch.
    uint32                                 LastRaySectorVisits = 0u;
};

// The calling thread's own scratch, which keeps its capacity across queries.
TraversalScratch& ThreadScratch()
{
    thread_local TraversalScratch tl_Scratch;
    return tl_Scratch;
}

// The calling thread's traversal scratch, or a scratch of the lease's own when a visit on this thread
// starts another traversal.
class TraversalScratchLease
{
public:
    TraversalScratchLease()
    {
        TraversalScratch& threadScratch = ThreadScratch();
        m_Scratch = threadScratch.InUse ? &m_Nested.emplace() : &threadScratch;
        m_Scratch->InUse = true;
        m_Scratch->Frontier.clear();
        m_Scratch->Waiting.clear();
        if (!m_Scratch->Visited.empty())
            m_Scratch->Visited.clear();
    }
    ~TraversalScratchLease()
    {
        if (m_Scratch->Visited.bucket_count() > kMaxRetainedVisitedBuckets)
            m_Scratch->Visited = FastHashSet<GameEngine::ECS::EntityHandle, GameEngine::ECS::EntityHandleHash>{};
        m_Scratch->InUse = false;
    }
    TraversalScratchLease(const TraversalScratchLease&) = delete;
    TraversalScratchLease& operator=(const TraversalScratchLease&) = delete;

    TraversalScratch& Scratch() { return *m_Scratch; }

private:
    std::optional<TraversalScratch> m_Nested;
    TraversalScratch*               m_Scratch = nullptr;
};

bool EntersLater(const TopLevelEntry& a, const TopLevelEntry& b) { return a.TEnter > b.TEnter; }
bool HitEntersLater(const SectorRayHit& a, const SectorRayHit& b) { return a.TEnter > b.TEnter; }

void PushWaitingHit(std::vector<SectorRayHit>& waiting, const SectorRayHit& hit)
{
    waiting.push_back(hit);
    std::push_heap(waiting.begin(), waiting.end(), HitEntersLater);
}

// The ray of a traversal relative to its home sector: the exact origin's offset from the home
// sector's anchor, in double.
struct TopLevelRay
{
    Vector3Int              Home{};
    Mathematics::Vector3F64 Offset{};
    Vector3                 Direction{};
    double                  MaxDistance = 0.0;
};

// One axis of the slab test of the ray against the cells of sectors [minKey, maxKey], in double:
// narrows [tMin, tMax] and returns false when it empties. The cells are relative to the home anchor.
bool NarrowToSectorSlab(int32 minKey, int32 maxKey, int32 home, double offset, float32 direction,
                        double& tMin, double& tMax)
{
    const double low  = (static_cast<double>(minKey) - home) * Mathematics::kWorldSectorSize
                      - kHalfSectorMeters - offset;
    const double high = (static_cast<double>(maxKey) - home) * Mathematics::kWorldSectorSize
                      + kHalfSectorMeters - offset;
    if (std::abs(direction) < kParallelDirection)
        return low <= 0.0 && 0.0 <= high;
    const double inverse = 1.0 / static_cast<double>(direction);
    double t0 = low * inverse;
    double t1 = high * inverse;
    if (t0 > t1) std::swap(t0, t1);
    tMin = std::max(tMin, t0);
    tMax = std::min(tMax, t1);
    return tMin <= tMax;
}

// Pushes `nodeIndex` with the ray's entry into its cells when the ray enters them within its reach.
void PushNodeIfEntered(const TopLevelRay& ray, const TopLevel& top, uint32 nodeIndex,
                       std::vector<TopLevelEntry>& frontier)
{
    const TopLevelNode& node = top.Nodes[nodeIndex];
    double tMin = 0.0;
    double tMax = ray.MaxDistance;
    if (!NarrowToSectorSlab(node.Min.x, node.Max.x, ray.Home.x, ray.Offset.X, ray.Direction.x, tMin, tMax)
        || !NarrowToSectorSlab(node.Min.y, node.Max.y, ray.Home.y, ray.Offset.Y, ray.Direction.y, tMin, tMax)
        || !NarrowToSectorSlab(node.Min.z, node.Max.z, ray.Home.z, ray.Offset.Z, ray.Direction.z, tMin, tMax))
        return;
    frontier.push_back({tMin, nodeIndex});
    std::push_heap(frontier.begin(), frontier.end(), EntersLater);
}

// Adds the hits of `sector` to the waiting hits, with the ray rebased into the sector's frame.
void CollectRayHitsInSector(const OccupiedSector& sector, const Mathematics::WorldRay& ray,
                            const TraverseRayOptions& options, std::vector<SectorRayHit>& waiting)
{
    TraverseRay(*sector.State, RayInSector(ray, sector.Key), options,
        [&waiting](const TlasInstance& inst, float32 tEnter, float32 tExit) -> bool {
            PushWaitingHit(waiting, {inst, tEnter, tExit});
            return true;
        });
}

// Adds the hit of an oversize instance, tested in its own frame, to the waiting hits.
void CollectOversizeRayHit(const TlasLeaf& entry, const Mathematics::WorldRay& ray,
                           const TraverseRayOptions& options, std::vector<SectorRayHit>& waiting)
{
    if (!LeafPassesFilter(entry, options.LayerMask, options.IgnoreEntities))
        return;
    float32 tEnter = 0.0f;
    float32 tExit  = 0.0f;
    if (RayAabb(RayInSector(ray, entry.OwningSector), entry.Bounds, options.MaxDistance, tEnter, tExit))
        PushWaitingHit(waiting, {ToInstance(entry), tEnter, tExit});
}

// Visits the waiting hits that enter at or before `bound`, nearest first, once per entity. Returns
// false when `visit` asks to stop.
bool DispatchWaitingHits(TraversalScratch& scratch, double bound,
                         FunctionRef<bool(const TlasInstance&, float32, float32)> visit, uint32& visited)
{
    std::vector<SectorRayHit>& waiting = scratch.Waiting;
    while (!waiting.empty() && waiting.front().TEnter <= bound)
    {
        std::pop_heap(waiting.begin(), waiting.end(), HitEntersLater);
        const SectorRayHit hit = waiting.back();
        waiting.pop_back();
        if (!scratch.Visited.insert(hit.Inst.Entity).second)
            continue;  // replicated entity already reported
        ++visited;
        if (!visit(hit.Inst, hit.TEnter, hit.TExit))
            return false;
    }
    return true;
}

// Visits the occupied sectors that `ray` enters in the order of its entry into their cells. Before each
// node, the hits that enter at or before the node's entry go to `visit`. Returns false when `visit`
// asks to stop.
bool VisitSectorsAlongRay(const TopLevel& top, const Mathematics::WorldRay& ray, const TraverseRayOptions& options,
                          TraversalScratch& scratch, FunctionRef<bool(const TlasInstance&, float32, float32)> visit,
                          uint32& visited, uint32& sectorVisits)
{
    TopLevelRay topRay;
    Vector3 local;
    ray.Origin.ToSector(topRay.Home, local);
    topRay.Offset      = ray.Origin.ExactOffsetFrom(SectorAnchor(topRay.Home));
    topRay.Direction   = ray.Direction;
    topRay.MaxDistance = options.MaxDistance;

    std::vector<TopLevelEntry>& frontier = scratch.Frontier;
    PushNodeIfEntered(topRay, top, 0u, frontier);
    while (!frontier.empty())
    {
        std::pop_heap(frontier.begin(), frontier.end(), EntersLater);
        const TopLevelEntry entry = frontier.back();
        frontier.pop_back();
        if (!DispatchWaitingHits(scratch, entry.TEnter, visit, visited))
            return false;
        const TopLevelNode& node = top.Nodes[entry.Node];
        if (node.FirstChild == 0u)
        {
            ++sectorVisits;
            CollectRayHitsInSector(top.Sectors[node.Sector], ray, options, scratch.Waiting);
            continue;
        }
        PushNodeIfEntered(topRay, top, node.FirstChild, frontier);
        PushNodeIfEntered(topRay, top, node.FirstChild + 1u, frontier);
    }
    return true;
}

}  // anon namespace

uint32 TraverseRayAcrossSectors(const SceneTlasImpl& impl,
                                const Mathematics::WorldRay& ray,
                                const TraverseRayOptions& options,
                                FunctionRef<bool(const TlasInstance&,
                                                 float32 tEnter,
                                                 float32 tExit)> visit)
{
    // A hit waits until no sector left can hold a nearer one. Every box has a leaf in each sector that
    // it overlaps, or is in the oversize list, so a hit in a sector not visited yet enters no earlier
    // than that sector's cell.
    TraversalScratchLease lease;
    TraversalScratch& scratch = lease.Scratch();
    for (const TlasLeaf& entry : impl.Oversize)
        CollectOversizeRayHit(entry, ray, options, scratch.Waiting);

    uint32 visited = 0u;
    uint32 sectorVisits = 0u;
    const bool keepGoing = impl.Top.Nodes.empty()
        || VisitSectorsAlongRay(impl.Top, ray, options, scratch, visit, visited, sectorVisits);
    if (keepGoing)
        DispatchWaitingHits(scratch, std::numeric_limits<double>::infinity(), visit, visited);
    ThreadScratch().LastRaySectorVisits = sectorVisits;
    return visited;
}

uint32 SectorsVisitedByLastRayOnThisThread()
{
    return ThreadScratch().LastRaySectorVisits;
}

namespace
{

// Writes `planes`, relative to `planeOrigin`, into `out` in the frame of sector `key`. A point
// p = anchor + local gives dot(n, p - planeOrigin) + d = dot(n, local) + d', with
// d' = d - dot(n, planeOrigin - anchor) in double, rounded once.
void PlanesInSector(std::span<const Mathematics::Plane> planes,
                    const Mathematics::WorldPosition& planeOrigin,
                    const Vector3Int& key,
                    std::span<Mathematics::Plane> out)
{
    const Mathematics::Vector3F64 offset = planeOrigin.ExactOffsetFrom(SectorAnchor(key));
    for (std::size_t planeIndex = 0; planeIndex < planes.size(); ++planeIndex)
    {
        const Mathematics::Plane& plane = planes[planeIndex];
        const double shift = static_cast<double>(plane.normal.x) * offset.X
                           + static_cast<double>(plane.normal.y) * offset.Y
                           + static_cast<double>(plane.normal.z) * offset.Z;
        out[planeIndex] = Mathematics::Plane{plane.normal, static_cast<float32>(static_cast<double>(plane.d) - shift)};
    }
}

// False when one of `planes`, relative to `planeOrigin`, has every cell of `node` outside it. Tested in
// double with the box's positive vertex, as the kernel's FrustumAabb tests a leaf.
bool PlanesKeepNode(std::span<const Mathematics::Plane> planes, const Mathematics::WorldPosition& planeOrigin,
                    const TopLevelNode& node)
{
    const Mathematics::Vector3F64 low  = SectorAnchor(node.Min).ExactOffsetFrom(planeOrigin);
    const Mathematics::Vector3F64 high = SectorAnchor(node.Max).ExactOffsetFrom(planeOrigin);
    for (const Mathematics::Plane& plane : planes)
    {
        const double x = plane.normal.x >= 0.0f ? high.X + kHalfSectorMeters : low.X - kHalfSectorMeters;
        const double y = plane.normal.y >= 0.0f ? high.Y + kHalfSectorMeters : low.Y - kHalfSectorMeters;
        const double z = plane.normal.z >= 0.0f ? high.Z + kHalfSectorMeters : low.Z - kHalfSectorMeters;
        const double distance = static_cast<double>(plane.normal.x) * x + static_cast<double>(plane.normal.y) * y
                              + static_cast<double>(plane.normal.z) * z + static_cast<double>(plane.d);
        if (distance < 0.0)
            return false;
    }
    return true;
}

// Visits each entity of `sector` that `sectorPlanes` keep and `dedup` does not hold yet, and adds it
// to `dedup`. `sectorPlanes` are in the sector's frame. Returns the count of new visits.
uint32 VisitNewFrustumHitsInSector(const SectorState& sector,
                                   std::span<const Mathematics::Plane> sectorPlanes,
                                   const TraverseFrustumOptions& options,
                                   FastHashSet<GameEngine::ECS::EntityHandle, GameEngine::ECS::EntityHandleHash>& dedup,
                                   FunctionRef<void(const TlasInstance&)> visit)
{
    uint32 visited = 0u;
    TraverseFrustum(sector, sectorPlanes, options,
        [&dedup, &visited, &visit](const TlasInstance& inst) {
            if (!dedup.insert(inst.Entity).second)
                return;
            ++visited;
            visit(inst);
        });
    return visited;
}

}  // anon namespace

uint32 TraverseFrustumAcrossSectors(const SceneTlasImpl& impl,
                                    const Mathematics::WorldPosition& planeOrigin,
                                    std::span<const Mathematics::Plane> planes,
                                    const TraverseFrustumOptions& options,
                                    FunctionRef<void(const TlasInstance&)> visit)
{
    if (planes.empty())
        return 0u;

    // Six planes for a box or a view frustum stay inline.
    InlineVector<Mathematics::Plane, 8> sectorPlanes;
    sectorPlanes.Resize(planes.size(), Mathematics::Plane{});

    // An entity in the oversize list has no leaf in a sector, so it needs no dedup.
    uint32 visited = 0u;
    for (const TlasLeaf& entry : impl.Oversize)
    {
        if (!entry.LayerMask.Intersects(options.LayerMask))
            continue;
        PlanesInSector(planes, planeOrigin, entry.OwningSector, sectorPlanes);
        if (!FrustumAabb(sectorPlanes, entry.Bounds))
            continue;
        ++visited;
        visit(ToInstance(entry));
    }

    const TopLevel& top = impl.Top;
    if (top.Nodes.empty())
        return visited;
    TraversalScratchLease lease;
    std::array<uint32, kMaxStackDepth> stack;
    int sp = 0;
    stack[sp++] = 0u;
    while (sp > 0)
    {
        const TopLevelNode& node = top.Nodes[stack[--sp]];
        if (!PlanesKeepNode(planes, planeOrigin, node))
            continue;
        if (node.FirstChild == 0u)
        {
            const OccupiedSector& sector = top.Sectors[node.Sector];
            PlanesInSector(planes, planeOrigin, sector.Key, sectorPlanes);
            visited += VisitNewFrustumHitsInSector(*sector.State, sectorPlanes, options, lease.Scratch().Visited, visit);
            continue;
        }
        assert(sp + 2 <= static_cast<int>(stack.size()) && "the tree over the occupied sectors is deeper than the stack");
        stack[sp++] = node.FirstChild + 1u;
        stack[sp++] = node.FirstChild;
    }
    return visited;
}

}  // namespace GameEngine::Scene::Internal
